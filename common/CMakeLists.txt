add_library(ogi_core INTERFACE)

# C351 independent Original: Root installs after all-four source-first.
# Frozen proposal path maps tests/ to the established test/ directory only.
if(BUILD_TESTING AND (OGI_BUILD_MEMORY OR OGI_BUILD_NATURAL))
  add_executable(ogi_common_test_utf8_scalar test/test_utf8_scalar.cpp)
  target_compile_features(ogi_common_test_utf8_scalar PRIVATE cxx_std_26)
  target_link_libraries(ogi_common_test_utf8_scalar PRIVATE ogi::memory)
  add_test(NAME common.test_utf8_scalar COMMAND ogi_common_test_utf8_scalar)
endif()

add_library(ogi::core ALIAS ogi_core)

set_target_properties(ogi_core PROPERTIES
  EXPORT_NAME core
  EXPORT_NO_SYSTEM TRUE
)

target_include_directories(ogi_core INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<BUILD_INTERFACE:${OGI_GENERATED_INCLUDE_DIR}>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

target_compile_definitions(ogi_core INTERFACE
  $<$<PLATFORM_ID:Linux>:_GNU_SOURCE>
)

target_link_libraries(ogi_core INTERFACE ogi::cppmagic)

# Normalize natural first: its compiled owner dependency must use one profile,
# including a natural-only selection with OGI_BUILD_MEMORY left OFF.
if(OGI_BUILD_NATURAL)
  set(OGI_NATURAL_SANITIZER "${OGI_SANITIZER_EFFECTIVE}" CACHE STRING
    "Natural arithmetic production profile: none, address, undefined, thread")
  string(TOLOWER "${OGI_NATURAL_SANITIZER}" _ogi_natural_sanitizer)
  if(_ogi_natural_sanitizer STREQUAL "asan")
    set(_ogi_natural_sanitizer address)
  elseif(_ogi_natural_sanitizer STREQUAL "ubsan")
    set(_ogi_natural_sanitizer undefined)
  elseif(_ogi_natural_sanitizer STREQUAL "tsan")
    set(_ogi_natural_sanitizer thread)
  endif()
  if(NOT _ogi_natural_sanitizer MATCHES "^(none|address|undefined|thread)$")
    message(FATAL_ERROR "Unsupported OGI_NATURAL_SANITIZER='${OGI_NATURAL_SANITIZER}'")
  endif()
endif()

# Optional compiled ownership; callers retain allocation and resource policy.
if(OGI_BUILD_MEMORY OR OGI_BUILD_NATURAL)
  set(_ogi_memory_default "${OGI_SANITIZER_EFFECTIVE}")
  if(OGI_BUILD_NATURAL)
    set(_ogi_memory_default "${_ogi_natural_sanitizer}")
  endif()
  set(OGI_MEMORY_SANITIZER "${_ogi_memory_default}" CACHE STRING
    "Memory production profile: none, address, undefined, thread (asan/ubsan/tsan aliases accepted)")
  set_property(CACHE OGI_MEMORY_SANITIZER PROPERTY STRINGS
    none address undefined thread asan ubsan tsan)
  string(TOLOWER "${OGI_MEMORY_SANITIZER}" _ogi_memory_sanitizer)
  if(_ogi_memory_sanitizer STREQUAL "asan")
    set(_ogi_memory_sanitizer address)
  elseif(_ogi_memory_sanitizer STREQUAL "ubsan")
    set(_ogi_memory_sanitizer undefined)
  elseif(_ogi_memory_sanitizer STREQUAL "tsan")
    set(_ogi_memory_sanitizer thread)
  endif()
  if(NOT _ogi_memory_sanitizer MATCHES "^(none|address|undefined|thread)$")
    message(FATAL_ERROR "Unsupported OGI_MEMORY_SANITIZER='${OGI_MEMORY_SANITIZER}'")
  endif()
  if(OGI_BUILD_NATURAL AND NOT _ogi_memory_sanitizer STREQUAL _ogi_natural_sanitizer)
    message(FATAL_ERROR
      "ogi::natural sanitizer profile '${_ogi_natural_sanitizer}' requires matching ogi::memory profile; got '${_ogi_memory_sanitizer}'")
  endif()
  add_library(ogi_memory STATIC src/owned_aligned_region.cpp src/owned_byte_storage.cpp src/owned_c_string.cpp src/utf8_scalar.cpp src/external_id_index.cpp src/fallible_sort_u64.cpp)
  target_sources(ogi_memory PRIVATE src/reclaiming_heap.cpp)
  add_library(ogi::memory ALIAS ogi_memory)
  set_target_properties(ogi_memory PROPERTIES
    EXPORT_NAME memory
    EXPORT_NO_SYSTEM TRUE
    OGI_MEMORY_SANITIZER_EFFECTIVE "${_ogi_memory_sanitizer}"
    EXPORT_PROPERTIES OGI_MEMORY_SANITIZER_EFFECTIVE)
  target_link_libraries(ogi_memory PUBLIC ogi::core)
  target_compile_options(ogi_memory PRIVATE
    $<$<COMPILE_LANG_AND_ID:CXX,GNU>:-fno-exceptions>
    $<$<COMPILE_LANG_AND_ID:CXX,GNU>:-fno-rtti>
    $<$<COMPILE_LANG_AND_ID:CXX,GNU>:-nostdinc++>)
  target_compile_definitions(ogi_memory PRIVATE OGI_STRICT_RUNTIME=1)
  if(NOT _ogi_memory_sanitizer STREQUAL "none")
    target_compile_options(ogi_memory PUBLIC
      "-fsanitize=${_ogi_memory_sanitizer}" -fno-omit-frame-pointer)
    target_link_options(ogi_memory PUBLIC "-fsanitize=${_ogi_memory_sanitizer}")
    if(_ogi_memory_sanitizer STREQUAL "undefined")
      target_compile_options(ogi_memory PUBLIC -fno-sanitize-recover=undefined)
      target_link_options(ogi_memory PUBLIC -fno-sanitize-recover=undefined)
    endif()
  endif()
  unset(_ogi_memory_default)
  unset(_ogi_memory_sanitizer)
endif()

# Optional compiled arithmetic; allocation and resource policy stay in callers.
if(OGI_BUILD_NATURAL)
  add_library(ogi_natural STATIC src/bounded_natural.cpp src/owned_natural.cpp)
  add_library(ogi::natural ALIAS ogi_natural)
  set_target_properties(ogi_natural PROPERTIES EXPORT_NAME natural EXPORT_NO_SYSTEM TRUE
    OGI_NATURAL_SANITIZER_EFFECTIVE "${_ogi_natural_sanitizer}"
    EXPORT_PROPERTIES OGI_NATURAL_SANITIZER_EFFECTIVE)
  target_link_libraries(ogi_natural PUBLIC ogi::memory)
  target_compile_options(ogi_natural PRIVATE
    $<$<COMPILE_LANG_AND_ID:CXX,GNU>:-fno-exceptions>
    $<$<COMPILE_LANG_AND_ID:CXX,GNU>:-fno-rtti>
    $<$<COMPILE_LANG_AND_ID:CXX,GNU>:-nostdinc++>)
  target_compile_definitions(ogi_natural PRIVATE OGI_STRICT_RUNTIME=1)
  if(NOT _ogi_natural_sanitizer STREQUAL "none")
    target_compile_options(ogi_natural PUBLIC
      "-fsanitize=${_ogi_natural_sanitizer}" -fno-omit-frame-pointer)
    target_link_options(ogi_natural PUBLIC "-fsanitize=${_ogi_natural_sanitizer}")
    if(_ogi_natural_sanitizer STREQUAL "undefined")
      target_compile_options(ogi_natural PUBLIC -fno-sanitize-recover=undefined)
      target_link_options(ogi_natural PUBLIC -fno-sanitize-recover=undefined)
    endif()
  endif()
  unset(_ogi_natural_sanitizer)
endif()

# This optional compiled component does not change ogi::core's header-only
# linkage. Its callers supply buffer/path storage and choose lifetime policy.
if(OGI_BUILD_IO)
  set(OGI_IO_SANITIZER "${OGI_SANITIZER_EFFECTIVE}" CACHE STRING
    "I/O production profile: none, address, undefined, thread (asan/ubsan/tsan aliases accepted)")
  set_property(CACHE OGI_IO_SANITIZER PROPERTY STRINGS
    none address undefined thread asan ubsan tsan)
  string(TOLOWER "${OGI_IO_SANITIZER}" _ogi_io_sanitizer)
  if(_ogi_io_sanitizer STREQUAL "asan")
    set(_ogi_io_sanitizer address)
  elseif(_ogi_io_sanitizer STREQUAL "ubsan")
    set(_ogi_io_sanitizer undefined)
  elseif(_ogi_io_sanitizer STREQUAL "tsan")
    set(_ogi_io_sanitizer thread)
  endif()
  if(NOT _ogi_io_sanitizer MATCHES "^(none|address|undefined|thread)$")
    message(FATAL_ERROR "Unsupported OGI_IO_SANITIZER='${OGI_IO_SANITIZER}'")
  endif()
  add_library(ogi_io STATIC src/binary_cursor.cpp src/bounded_readonly_mapping.cpp src/buffered_fd_sink.cpp src/owned_buffered_fd_sink.cpp src/owned_readonly_file.cpp src/owned_temporary_directory.cpp src/owned_temporary_file.cpp src/prepared_output.cpp src/protobuf_reader.cpp src/stdio_row.cpp src/write_fd.cpp src/read_fd.cpp)
  target_sources(ogi_io PRIVATE src/byte_sink.cpp src/stdio_sink.cpp src/file_path.cpp
    src/gzip_reader.cpp src/platform_affinity.cpp src/deadline_stop.cpp)
  add_library(ogi::io ALIAS ogi_io)
  set_target_properties(ogi_io PROPERTIES
    EXPORT_NAME io
    EXPORT_NO_SYSTEM TRUE
    OGI_IO_SANITIZER_EFFECTIVE "${_ogi_io_sanitizer}"
    EXPORT_PROPERTIES OGI_IO_SANITIZER_EFFECTIVE)
  target_link_libraries(ogi_io PUBLIC ogi::core PRIVATE Threads::Threads)
  target_compile_options(ogi_io PRIVATE
    $<$<COMPILE_LANG_AND_ID:CXX,GNU>:-fno-exceptions>
    $<$<COMPILE_LANG_AND_ID:CXX,GNU>:-fno-rtti>
    $<$<COMPILE_LANG_AND_ID:CXX,GNU>:-nostdinc++>)
  target_compile_definitions(ogi_io PRIVATE OGI_STRICT_RUNTIME=1)
  if(NOT _ogi_io_sanitizer STREQUAL "none")
    target_compile_options(ogi_io PUBLIC
      "-fsanitize=${_ogi_io_sanitizer}" -fno-omit-frame-pointer)
    target_link_options(ogi_io PUBLIC "-fsanitize=${_ogi_io_sanitizer}")
    if(_ogi_io_sanitizer STREQUAL "undefined")
      target_compile_options(ogi_io PUBLIC -fno-sanitize-recover=undefined)
      target_link_options(ogi_io PUBLIC -fno-sanitize-recover=undefined)
    endif()
  endif()
  unset(_ogi_io_sanitizer)
endif()

# Non-installed CDRA experiment.  Keeping the include path on this explicit
# target prevents the prototype from leaking into ogi::core or the package.
add_library(ogi_cdra_experiment INTERFACE)
target_include_directories(ogi_cdra_experiment INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/experimental/include>)
target_link_libraries(ogi_cdra_experiment INTERFACE ogi::core)

# Compile-only proof that the prototype itself needs no hosted C++ runtime.
add_library(ogi_cdra_strict_compile OBJECT EXCLUDE_FROM_ALL
  experimental/test/cdra_strict_compile.cpp)
target_link_libraries(ogi_cdra_strict_compile PRIVATE
  ogi_cdra_experiment ogi::strict)

add_library(ogi_cdra_caller_compiled_strict_guard OBJECT EXCLUDE_FROM_ALL
  experimental/test/cdra_caller_compiled_strict.cpp)
target_compile_definitions(ogi_cdra_caller_compiled_strict_guard PRIVATE
  OGI_CDRA_CALLER_COMPILED=0)
target_link_libraries(ogi_cdra_caller_compiled_strict_guard PRIVATE
  ogi_cdra_experiment ogi::strict)

add_library(ogi_cdra_phase_recycle_strict_guard OBJECT EXCLUDE_FROM_ALL
  experimental/test/cdra_phase_recycle_strict.cpp)
target_compile_definitions(ogi_cdra_phase_recycle_strict_guard PRIVATE
  OGI_CDRA_PHASE_RECYCLE=0)
target_link_libraries(ogi_cdra_phase_recycle_strict_guard PRIVATE
  ogi_cdra_experiment ogi::strict)

add_library(ogi_cdra_heterogeneous_phase_strict_guard OBJECT EXCLUDE_FROM_ALL
  experimental/test/cdra_heterogeneous_phase_strict.cpp)
target_compile_definitions(ogi_cdra_heterogeneous_phase_strict_guard PRIVATE
  OGI_CDRA_HETEROGENEOUS_PHASE=0)
target_link_libraries(ogi_cdra_heterogeneous_phase_strict_guard PRIVATE
  ogi_cdra_experiment ogi::strict)

add_library(ogi_compiled_storage_phase_strict_guard OBJECT EXCLUDE_FROM_ALL
  experimental/test/compiled_storage_phase_strict.cpp)
target_compile_definitions(ogi_compiled_storage_phase_strict_guard PRIVATE
  OGI_COMPILED_STORAGE_PHASE=0)
target_link_libraries(ogi_compiled_storage_phase_strict_guard PRIVATE
  ogi_cdra_experiment ogi::strict)

add_library(ogi_compiled_group_phase_strict_guard OBJECT EXCLUDE_FROM_ALL
  experimental/test/compiled_group_phase_strict.cpp)
target_compile_definitions(ogi_compiled_group_phase_strict_guard PRIVATE
  OGI_COMPILED_GROUP_PHASE=0)
target_link_libraries(ogi_compiled_group_phase_strict_guard PRIVATE
  ogi_cdra_experiment ogi::strict)

add_library(ogi_compiled_recipe_transaction_strict_guard OBJECT EXCLUDE_FROM_ALL
  experimental/test/compiled_recipe_transaction_strict.cpp)
target_compile_definitions(ogi_compiled_recipe_transaction_strict_guard PRIVATE
  OGI_COMPILED_RECIPE_TRANSACTION=0)
target_link_libraries(ogi_compiled_recipe_transaction_strict_guard PRIVATE
  ogi_cdra_experiment ogi::strict)

add_library(ogi_compiled_motif_transaction_strict_guard OBJECT EXCLUDE_FROM_ALL
  experimental/test/compiled_motif_transaction_strict.cpp)
target_compile_definitions(ogi_compiled_motif_transaction_strict_guard PRIVATE
  OGI_COMPILED_MOTIF_TRANSACTION=0)
target_link_libraries(ogi_compiled_motif_transaction_strict_guard PRIVATE
  ogi_cdra_experiment ogi::strict)

add_library(ogi_threading INTERFACE)
add_library(ogi::threading ALIAS ogi_threading)
set_target_properties(ogi_threading PROPERTIES
  EXPORT_NAME threading
  EXPORT_NO_SYSTEM TRUE
)
target_link_libraries(ogi_threading INTERFACE ogi::core Threads::Threads)

add_library(ogi_coroutine INTERFACE)
add_library(ogi::coroutine ALIAS ogi_coroutine)
set_target_properties(ogi_coroutine PROPERTIES
  EXPORT_NAME coroutine
  EXPORT_NO_SYSTEM TRUE
)
target_link_libraries(ogi_coroutine INTERFACE ogi::threading)

add_library(ogi_executor INTERFACE)
add_library(ogi::executor ALIAS ogi_executor)
set_target_properties(ogi_executor PROPERTIES
  EXPORT_NAME executor
  EXPORT_NO_SYSTEM TRUE
)
target_link_libraries(ogi_executor INTERFACE ogi::coroutine)

add_library(ogi_reactor INTERFACE)
add_library(ogi::reactor ALIAS ogi_reactor)
set_target_properties(ogi_reactor PROPERTIES
  EXPORT_NAME reactor
  EXPORT_NO_SYSTEM TRUE
)
target_link_libraries(ogi_reactor INTERFACE ogi::coroutine)

add_library(ogi_common INTERFACE)
add_library(ogi::common ALIAS ogi_common)

set_target_properties(ogi_common PROPERTIES
  EXPORT_NAME common
  EXPORT_NO_SYSTEM TRUE
)

target_link_libraries(ogi_common INTERFACE
  ogi::executor
  ogi::reactor
)

if(BUILD_TESTING)
  ogi_add_test_executable(common ogi_common_test_stdint_header_compat
    test/test_stdint_header_compat.cpp ogi::core)
  target_sources(ogi_common_test_stdint_header_compat PRIVATE
    test/stdint_header_compat_libogi_first.cpp
    test/stdint_header_compat_magic_first.cpp
    test/stdint_header_compat_partial.cpp)
  ogi_add_test_executable(common ogi_common_test_load_le_u64
    test/test_load_le_u64.cpp ogi::core)
  target_sources(ogi_common_test_load_le_u64 PRIVATE
    test/load_le_u64_reverse_headers.cpp)
  ogi_add_test_executable(common ogi_common_test_lock_guard
    test/test_lock_guard.cpp ogi::common)
  target_sources(ogi_common_test_lock_guard PRIVATE
    test/lock_guard_pthread_headers.cpp)
  ogi_add_test_executable(common ogi_common_test_byte_callback_allocator
    test/test_byte_callback_allocator.cpp ogi::core)
  target_sources(ogi_common_test_byte_callback_allocator PRIVATE
    test/byte_callback_allocator_reverse_headers.cpp)
  ogi_add_test_executable(common ogi_common_test_parse_decimal_u64
    test/test_parse_decimal_u64.cpp ogi::core)
  target_sources(ogi_common_test_parse_decimal_u64 PRIVATE
    test/parse_decimal_u64_reverse_headers.cpp)
  ogi_add_test_executable(common ogi_common_test_fallible_sort_u64
    test/test_fallible_sort_u64.cpp ogi::core)
  ogi_add_test_executable(common ogi_common_test_fallible_sort_u64_sort_then_types
    test/test_fallible_sort_u64_sort_then_types.cpp ogi::core)
  ogi_add_test_executable(common ogi_common_test_fallible_sort_u64_types_then_sort
    test/test_fallible_sort_u64_types_then_sort.cpp ogi::core)
endif()

if(BUILD_TESTING AND OGI_BUILD_IO)
  ogi_add_test_executable(common ogi_common_test_protobuf_writer
    test/test_protobuf_writer.cpp ogi::io)
  ogi_add_test_executable(common ogi_common_test_gzip_reader
    test/test_gzip_reader.cpp ogi::io)
  ogi_add_test_executable(common ogi_common_test_file_path
    test/test_file_path.cpp ogi::io)
  ogi_add_test_executable(common ogi_common_test_platform_runtime
    test/test_platform_runtime.cpp ogi::io)
  ogi_add_test_executable(common ogi_common_test_write_fd
    test/test_write_fd.cpp ogi::io)
  target_link_options(ogi_common_test_write_fd PRIVATE "LINKER:--wrap=write")
  set_tests_properties(common.test_write_fd PROPERTIES TIMEOUT 120)
endif()

if(BUILD_TESTING AND TARGET ogi_memory)
  ogi_add_test_executable(common ogi_common_test_reclaiming_heap
    test/test_reclaiming_heap.cpp ogi::memory)
  if(OGI_BUILD_IO)
    ogi_add_test_executable(common ogi_common_test_sha256_json
      test/test_sha256_json.cpp ogi::io)
    target_link_libraries(ogi_common_test_sha256_json PRIVATE ogi::memory)
  endif()
endif()

if(BUILD_TESTING AND OGI_BUILD_IO)
  ogi_add_test_executable(common ogi_common_test_buffered_fd_sink
    test/test_buffered_fd_sink.cpp ogi::io)
  # Deterministic syscall edge cases stay in the test binary, without a
  # production callback/hook API. GNU ld and lld support this native option.
  target_link_options(ogi_common_test_buffered_fd_sink PRIVATE
    "LINKER:--wrap=write")
endif()

if(BUILD_TESTING AND OGI_BUILD_IO)
  ogi_add_test_executable(common ogi_common_test_owned_temporary_file
    test/test_owned_temporary_file.cpp ogi::io)
  target_link_options(ogi_common_test_owned_temporary_file PRIVATE
    "LINKER:--wrap=fstat" "LINKER:--wrap=fcntl" "LINKER:--wrap=lstat"
    "LINKER:--wrap=link" "LINKER:--wrap=unlink" "LINKER:--wrap=close"
    "LINKER:--wrap=write")
endif()

if(BUILD_TESTING AND NOT OGI_STRICT_RUNTIME)
  ogi_add_test_executable(common ogi_common_test_cdra test/test_cdra.cpp
    ogi_cdra_experiment)
  ogi_add_test_executable(common ogi_common_test_cdra_frontier
    test/test_cdra_frontier.cpp ogi_cdra_experiment)
  ogi_add_test_executable(common ogi_common_test_cdra_planned_builder
    test/test_cdra_planned_builder.cpp ogi_cdra_experiment)
  ogi_add_test_executable(common ogi_common_test_allocator test/test_allocator.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_allocator_sanitizer test/test_allocator_sanitizer.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_alloc_observability test/test_alloc_observability.cpp ogi::common)
  target_compile_definitions(ogi_common_test_alloc_observability PRIVATE
    OGI_CHAIN_ALLOCATOR_DEBUG=1
    OGI_CONTAINER_OBSERVABILITY=1
    OGI_CHAIN_ENABLE_TEST_HOOKS=1)
  ogi_add_test_executable(common ogi_common_test_alloc_observability_counters_off
    test/test_alloc_observability_counters_off.cpp ogi::common)
  target_compile_definitions(ogi_common_test_alloc_observability_counters_off
    PRIVATE OGI_CONTAINER_OBSERVABILITY=0)
  ogi_add_test_executable(common ogi_common_test_bump_allocator test/test_bump_allocator.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_canonical_key test/test_canonical_key.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_capi test/test_capi.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_chase_lev_deque test/test_chase_lev_deque.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_chain_allocator test/test_chain_allocator.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_chain_allocator_debug test/test_chain_allocator_debug.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_chain_allocator_slab test/test_chain_allocator_slab.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_chain_allocator_submin_bin
    test/test_chain_allocator_submin_bin.cpp ogi::common)
  target_compile_definitions(ogi_common_test_chain_allocator_submin_bin PRIVATE
    OGI_CHAIN_ALLOCATOR_DEBUG=1)
  # Reduced-cap binary covers split/trim boundaries in normal CTest runs;
  # the uncapped binary below is the manual --slow production-cap gate.
  ogi_add_test_executable(common ogi_common_test_chain_extent_bounds test/test_chain_extent_bounds.cpp ogi::common)
  target_compile_definitions(ogi_common_test_chain_extent_bounds PRIVATE
    OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES=4096)
  ogi_add_test_executable(common ogi_common_test_chain_extent_bounds_uncapped
    test/test_chain_extent_bounds.cpp ogi::common
    common.test_chain_extent_bounds_uncapped)
  ogi_add_test_executable(common ogi_common_test_chain_insert_range
    test/test_chain_insert_range.cpp ogi::common)
  target_compile_definitions(ogi_common_test_chain_insert_range PRIVATE
    OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES=4096)
  ogi_add_test_executable(common ogi_common_test_chain_reserve
    test/test_chain_reserve.cpp ogi::common)
  target_compile_definitions(ogi_common_test_chain_reserve PRIVATE
    OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES=4096)
  ogi_add_test_executable(common ogi_common_test_chain_rope test/test_chain_rope.cpp ogi::common)
  target_compile_definitions(ogi_common_test_chain_rope PRIVATE
    OGI_CHAIN_ENABLE_TEST_HOOKS=1)
  ogi_add_test_executable(common ogi_common_test_chain_treap_incremental
    test/test_chain_treap_incremental.cpp ogi::common)
  target_compile_definitions(ogi_common_test_chain_treap_incremental PRIVATE
    OGI_CHAIN_ALLOCATOR_DEBUG=1
    OGI_CONTAINER_OBSERVABILITY=1
    OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES=4096)
  ogi_add_test_executable(common ogi_common_test_chain_repack
    test/test_chain_repack.cpp ogi::common)
  target_compile_definitions(ogi_common_test_chain_repack PRIVATE
    OGI_CHAIN_ALLOCATOR_DEBUG=1
    OGI_CONTAINER_OBSERVABILITY=1
    OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES=4096)
  ogi_add_test_executable(common ogi_common_test_coro_cancel test/test_coro_cancel.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_coro_combinators test/test_coro_combinators.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_coro_exception_capture test/test_coro_exception_capture.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_coro_exec_stress test/test_coro_exec_stress.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_coro_io test/test_coro_io.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_coro_reactor test/test_coro_reactor.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_socket_io
    test/test_socket_io.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_coro_spawn_tuple test/test_coro_spawn_tuple.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_coro_strand test/test_coro_strand.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_coro_sync test/test_coro_sync.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_coro_task test/test_coro_task.cpp ogi::common)
  target_compile_definitions(ogi_common_test_coro_task PRIVATE
    OGI_CORO_TASK_TEST_HOOKS=1
    OGI_FUTEX_TEST_HOOKS=1)
  ogi_add_test_executable(common ogi_common_test_coro_traits test/test_coro_traits.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_container_planning
    test/test_container_planning.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_destroy_queue test/test_destroy_queue.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_executor_lifetime test/test_executor_lifetime.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_executor_plan test/test_executor_plan.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_fenwick test/test_fenwick.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_flat_map test/test_flat_map.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_fnv1a test/test_fnv1a.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_format test/test_format.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_frame_alloc test/test_frame_alloc.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_function_ref test/test_function_ref.cpp ogi::common)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    ogi_add_test_executable(common ogi_common_test_futex test/test_futex.cpp
      ogi::common)
  endif()
  ogi_add_test_executable(common ogi_common_test_hash test/test_hash.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_hash_map test/test_hash_map.cpp ogi::common)
  target_compile_definitions(ogi_common_test_hash_map PRIVATE
    OGI_CONTAINER_OBSERVABILITY=1)
  ogi_add_test_executable(common ogi_common_test_inline_trait test/test_inline_trait.cpp ogi::common)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    ogi_add_test_executable(common ogi_common_test_linux_host_capabilities
      test/test_linux_host_capabilities.cpp ogi::common)
  endif()
  ogi_add_test_executable(common ogi_common_test_mman test/test_mman.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_mpsc_queue test/test_mpsc_queue.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_mpsc_queue_hooks test/test_mpsc_queue_hooks.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_optional test/test_optional.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_parallel_for
    test/test_parallel_for.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_page_allocator_concurrency
    test/test_page_allocator_concurrency.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_active_io_registry
    test/test_active_io_registry.cpp ogi::common)
  target_compile_definitions(ogi_common_test_active_io_registry PRIVATE
    OGI_CORO_REACTOR_TEST_HOOKS=1)
  ogi_add_test_executable(common ogi_common_test_pthread_capabilities
    test/test_pthread_capabilities.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_pthread_spinlock test/test_pthread_spinlock.cpp ogi::common)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    ogi_add_test_executable(common ogi_common_test_pthread_thread_affinity
      test/test_pthread_thread_affinity.cpp ogi::common)
  endif()
  ogi_add_test_executable(common ogi_common_test_queue test/test_queue.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_ranges test/test_ranges.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_resource test/test_resource.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_runtime_storage
    test/test_runtime_storage.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_runtime_plan
    test/test_runtime_plan.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_runtime_structured
    test/test_runtime_structured.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_runtime_documentation
    test/test_runtime_documentation.cpp ogi::common)
  target_compile_definitions(ogi_common_test_runtime_plan PRIVATE
    OGI_RUNTIME_TEST_HOOKS=1)

  ogi_test_command(_ogi_runtime_documentation_command
    ogi_common_test_runtime_documentation)
  add_test(NAME common.test_runtime_documentation_formulas
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test/test_runtime_documentation.sh
      ${_ogi_runtime_documentation_command})
  set_tests_properties(common.test_runtime_documentation_formulas PROPERTIES
    LABELS "common;documentation"
    TIMEOUT 120)
  unset(_ogi_runtime_documentation_command)

  ogi_add_test_executable(common ogi_common_example_planned_runtime
    examples/planned_runtime.cpp ogi::common common.example_planned_runtime)
  ogi_add_test_executable(common ogi_common_test_sanitizer test/test_sanitizer.cpp ogi::common)
  if(OGI_SANITIZER_EFFECTIVE STREQUAL "asan")
    ogi_test_command(_ogi_sanitizer_test_command ogi_common_test_sanitizer)
    if(CMAKE_HOST_SYSTEM_NAME STREQUAL "FreeBSD")
      add_test(NAME common.test_sanitizer_linuxulator_env
        COMMAND ${_ogi_sanitizer_test_command} --linuxulator-env-probe)
      set_tests_properties(common.test_sanitizer_linuxulator_env PROPERTIES
        LABELS common
        TIMEOUT 120)
    endif()

    add_test(NAME common.test_sanitizer_intentional_overflow
      COMMAND ${_ogi_sanitizer_test_command} --intentional-overflow)
    set_tests_properties(common.test_sanitizer_intentional_overflow PROPERTIES
      LABELS common
      TIMEOUT 120
      WILL_FAIL TRUE)
    unset(_ogi_sanitizer_test_command)
  endif()
  ogi_add_test_executable(common ogi_common_test_semiring test/test_semiring.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_small_vector test/test_small_vector.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_sort test/test_sort.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_sparse_matrix test/test_sparse_matrix.cpp ogi::common)
  target_compile_definitions(ogi_common_test_sparse_matrix PRIVATE
    OGI_RUNTIME_TEST_HOOKS=1)
  ogi_add_test_executable(common ogi_common_test_spawn_detached test/test_spawn_detached.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_string test/test_string.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_string_view test/test_string_view.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_task_scope
    test/test_task_scope.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_task_group
    test/test_task_group.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_timer
    test/test_timer.cpp ogi::common)
  target_compile_definitions(ogi_common_test_timer PRIVATE
    OGI_RUNTIME_TEST_HOOKS=1)
  ogi_add_test_executable(common ogi_common_test_thread_pool test/test_thread_pool.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_tuple test/test_tuple.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_u8text test/test_u8text.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_variant test/test_variant.cpp ogi::common)
  ogi_add_test_executable(common ogi_common_test_work_stealing test/test_work_stealing.cpp ogi::common)

  add_test(NAME common.test_runtime_benchmark_analyzers
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test/test_runtime_benchmark_analyzers.sh)
  set_tests_properties(common.test_runtime_benchmark_analyzers PROPERTIES
    LABELS "common;benchmark"
    TIMEOUT 30)

  add_test(NAME common.test_cdra_benchmark_analyzer
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test/test_cdra_benchmark_analyzer.sh)
  set_tests_properties(common.test_cdra_benchmark_analyzer PROPERTIES
    LABELS "common;benchmark;cdra"
    TIMEOUT 30)

  add_test(NAME common.test_cdra_revision_benchmark_analyzer
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test/test_cdra_revision_benchmark_analyzer.sh)
  set_tests_properties(common.test_cdra_revision_benchmark_analyzer PROPERTIES
    LABELS "common;benchmark;cdra"
    TIMEOUT 30)

  add_test(NAME common.test_cdra_composite_benchmark_analyzer
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test/test_cdra_composite_benchmark_analyzer.sh)
  set_tests_properties(common.test_cdra_composite_benchmark_analyzer PROPERTIES
    LABELS "common;benchmark;cdra"
    TIMEOUT 30)

  add_test(NAME common.test_cdra_planned_builder_benchmark_analyzer
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test/test_cdra_planned_builder_benchmark_analyzer.sh)
  set_tests_properties(
    common.test_cdra_planned_builder_benchmark_analyzer PROPERTIES
      LABELS "common;benchmark;cdra"
      TIMEOUT 30)

  add_test(NAME common.test_cdra_topology_benchmark_analyzer
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test/test_cdra_topology_benchmark_analyzer.sh)
  set_tests_properties(
    common.test_cdra_topology_benchmark_analyzer PROPERTIES
      LABELS "common;benchmark;cdra"
      TIMEOUT 30)

  add_test(NAME common.test_cdra_builder_fast_path_benchmark_analyzer
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test/test_cdra_builder_fast_path_benchmark_analyzer.sh)
  set_tests_properties(
    common.test_cdra_builder_fast_path_benchmark_analyzer PROPERTIES
      LABELS "common;benchmark;cdra"
      TIMEOUT 30)

  add_test(NAME common.test_cdra_builder_teardown_benchmark_analyzer
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test/test_cdra_builder_teardown_benchmark_analyzer.sh)
  set_tests_properties(
    common.test_cdra_builder_teardown_benchmark_analyzer PROPERTIES
      LABELS "common;benchmark;cdra"
      TIMEOUT 30)

  add_test(NAME common.test_cdra_builder_segment_teardown_benchmark_analyzer
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test/test_cdra_builder_segment_teardown_benchmark_analyzer.sh)
  set_tests_properties(
    common.test_cdra_builder_segment_teardown_benchmark_analyzer PROPERTIES
      LABELS "common;benchmark;cdra"
      TIMEOUT 30)

  add_test(NAME common.test_cdra_builder_empty_release_benchmark_analyzer
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test/test_cdra_builder_empty_release_benchmark_analyzer.sh)
  set_tests_properties(
    common.test_cdra_builder_empty_release_benchmark_analyzer PROPERTIES
      LABELS "common;benchmark;cdra"
      TIMEOUT 30)

  add_test(NAME common.test_cdra_builder_suffix_trim_benchmark_analyzer
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test/test_cdra_builder_suffix_trim_benchmark_analyzer.sh)
  set_tests_properties(
    common.test_cdra_builder_suffix_trim_benchmark_analyzer PROPERTIES
      LABELS "common;benchmark;cdra"
      TIMEOUT 30)

  add_test(NAME common.test_cdra_builder_exact_tail_carve_benchmark_analyzer
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test/test_cdra_builder_exact_tail_carve_benchmark_analyzer.sh)
  set_tests_properties(
    common.test_cdra_builder_exact_tail_carve_benchmark_analyzer PROPERTIES
      LABELS "common;benchmark;cdra"
      TIMEOUT 30)

  add_test(NAME common.test_cdra_builder_detachable_tail_benchmark_analyzer
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test/test_cdra_builder_detachable_tail_benchmark_analyzer.sh)
  set_tests_properties(
    common.test_cdra_builder_detachable_tail_benchmark_analyzer PROPERTIES
      LABELS "common;benchmark;cdra"
      TIMEOUT 30)

  add_test(NAME common.test_cdra_quiescent_release_ticket_benchmark_analyzer
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test/test_cdra_quiescent_release_ticket_benchmark_analyzer.sh)
  set_tests_properties(
    common.test_cdra_quiescent_release_ticket_benchmark_analyzer PROPERTIES
      LABELS "common;benchmark;cdra"
      TIMEOUT 30)

  add_test(NAME common.test_cdra_caller_compiled_benchmark_analyzer
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test/test_cdra_caller_compiled_benchmark_analyzer.sh)
  set_tests_properties(
    common.test_cdra_caller_compiled_benchmark_analyzer PROPERTIES
      LABELS "common;benchmark;cdra"
      TIMEOUT 30)

  add_test(NAME common.test_cdra_phase_recycle_benchmark_analyzer
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test/test_cdra_phase_recycle_benchmark_analyzer.sh)
  set_tests_properties(
    common.test_cdra_phase_recycle_benchmark_analyzer PROPERTIES
      LABELS "common;benchmark;cdra"
      TIMEOUT 30)

  add_test(NAME common.test_cdra_heterogeneous_phase_benchmark_analyzer
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test/test_cdra_heterogeneous_phase_benchmark_analyzer.sh)
  set_tests_properties(
    common.test_cdra_heterogeneous_phase_benchmark_analyzer PROPERTIES
      LABELS "common;benchmark;cdra"
      TIMEOUT 30)

  add_test(NAME common.test_compiled_storage_phase_benchmark_analyzer
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test/test_compiled_storage_phase_benchmark_analyzer.sh)
  set_tests_properties(
    common.test_compiled_storage_phase_benchmark_analyzer PROPERTIES
      LABELS "common;benchmark;cdra"
      TIMEOUT 30)

  add_test(NAME common.test_compiled_group_phase_benchmark_analyzer
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test/test_compiled_group_phase_benchmark_analyzer.sh)
  set_tests_properties(
    common.test_compiled_group_phase_benchmark_analyzer PROPERTIES
      LABELS "common;benchmark;cdra"
      TIMEOUT 30)

  add_test(NAME common.test_compiled_recipe_transaction_benchmark_analyzer
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test/test_compiled_recipe_transaction_benchmark_analyzer.sh)
  set_tests_properties(
    common.test_compiled_recipe_transaction_benchmark_analyzer PROPERTIES
      LABELS "common;benchmark;cdra"
      TIMEOUT 30)

  add_test(NAME common.test_compiled_motif_transaction_benchmark_analyzer
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test/test_compiled_motif_transaction_benchmark_analyzer.sh)
  set_tests_properties(
    common.test_compiled_motif_transaction_benchmark_analyzer PROPERTIES
      LABELS "common;benchmark;cdra"
      TIMEOUT 30)

  add_test(NAME common.test_compiled_motif_confirmation_analyzer
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test/test_compiled_motif_confirmation_analyzer.sh)
  set_tests_properties(
    common.test_compiled_motif_confirmation_analyzer PROPERTIES
      LABELS "common;benchmark;cdra"
      TIMEOUT 30)

  add_test(NAME common.test_compiled_motif_host_qualification_analyzer
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test/test_compiled_motif_host_qualification_analyzer.sh)
  set_tests_properties(
    common.test_compiled_motif_host_qualification_analyzer PROPERTIES
      LABELS "common;benchmark;cdra"
      TIMEOUT 30)

  add_executable(ogi_common_bench_chase_lev_deque EXCLUDE_FROM_ALL
    bench/bench_chase_lev_deque.cpp)
  target_link_libraries(ogi_common_bench_chase_lev_deque PRIVATE
    ogi::common ogi_test_options)

  add_executable(ogi_common_bench_chain_allocator_slabs EXCLUDE_FROM_ALL
    bench/bench_chain_allocator_slabs.cpp)
  target_link_libraries(ogi_common_bench_chain_allocator_slabs PRIVATE
    ogi::common ogi_test_options)

  # Manual audit-handoff benchmark for chain::insert_range.  It prints paired
  # bulk/scalar rows for append-equivalent, mid-piece, boundary, non-trivial,
  # and sized-stride workloads, including piece/block counts and allocator
  # debug byte totals when available.
  add_executable(ogi_common_bench_chain_insert_range EXCLUDE_FROM_ALL
    bench/bench_chain_insert_range.cpp)
  target_link_libraries(ogi_common_bench_chain_insert_range PRIVATE
    ogi::common ogi_test_options)

  # Manual audit-handoff benchmark for the bulk-load allocation work.  It
  # compares chain tail production with and without reserve, flat_map repeated
  # insertion versus sorted/unsorted builders, and u8text scalar byte pushes
  # versus known-length append forwarding.
  add_executable(ogi_common_bench_bulk_load EXCLUDE_FROM_ALL
    bench/bench_bulk_load.cpp)
  target_link_libraries(ogi_common_bench_bulk_load PRIVATE
    ogi::common ogi_test_options)

  # Manual audit-handoff benchmark for allocation observability.  It prints
  # allocator memory snapshots, chain storage snapshots, and treap rebuild
  # counters for focused overhead workloads.  The target is EXCLUDE_FROM_ALL
  # and is compiled with allocator/container observability enabled so the
  # requested/slack and treap-counter columns are meaningful.
  add_executable(ogi_common_bench_alloc_observability EXCLUDE_FROM_ALL
    bench/bench_alloc_observability.cpp)
  target_compile_definitions(ogi_common_bench_alloc_observability PRIVATE
    OGI_CHAIN_ALLOCATOR_DEBUG=1
    OGI_CONTAINER_OBSERVABILITY=1)
  target_link_libraries(ogi_common_bench_alloc_observability PRIVATE
    ogi::common ogi_test_options)

  # Manual Phase 8 gate for mandatory admission-counter cost.  It is native,
  # dependency-clean, excluded from the default build, and prints TSV evidence.
  add_executable(ogi_common_bench_resource_counters EXCLUDE_FROM_ALL
    bench/bench_resource_counters.cpp)
  target_link_libraries(ogi_common_bench_resource_counters PRIVATE ogi::core)

  # Manual Phase 18 before/after harness. Test-only futex and queue hooks make
  # syscall and known-empty admission counts explicit without affecting any
  # production target.
  add_executable(ogi_common_bench_runtime_fast_paths EXCLUDE_FROM_ALL
    bench/bench_runtime_fast_paths.cpp)
  target_compile_definitions(ogi_common_bench_runtime_fast_paths PRIVATE
    OGI_FUTEX_TEST_HOOKS=1
    OGI_QUEUE_TEST_HOOKS=1)
  target_link_libraries(ogi_common_bench_runtime_fast_paths PRIVATE
    ogi::common ogi_test_options)

  # Manual Phase 23 E5 regression harness. It is intentionally compatible with
  # the frozen ef25422 API and measures one persistent coroutine through the
  # default-off WSE local post/execute and native park/wake paths.
  add_executable(ogi_common_bench_runtime_wse_e5 EXCLUDE_FROM_ALL
    bench/bench_runtime_wse_e5.cpp)
  target_compile_definitions(ogi_common_bench_runtime_wse_e5 PRIVATE
    OGI_FUTEX_TEST_HOOKS=1
    OGI_RUNTIME_TEST_HOOKS=1)
  target_link_libraries(ogi_common_bench_runtime_wse_e5 PRIVATE
    ogi::common ogi_test_options)

  # Manual Phase 23 timer-counter cost gate. The paired runner compiles the
  # same source against ef25422 and the candidate to isolate metric updates.
  add_executable(ogi_common_bench_timer_metric_regression EXCLUDE_FROM_ALL
    bench/bench_timer_metric_regression.cpp)
  target_compile_definitions(ogi_common_bench_timer_metric_regression PRIVATE
    OGI_RUNTIME_TEST_HOOKS=1)
  target_link_libraries(ogi_common_bench_timer_metric_regression PRIVATE
    ogi::common ogi_test_options)

  # Manual Phase 19 before/after harness. It combines compiler frame-size
  # corpus rows, frame-domain/advice boundary counts, and backend-attributed
  # reactor transactions without counting peer-side readiness syscalls.
  add_executable(ogi_common_bench_runtime_cliffs EXCLUDE_FROM_ALL
    bench/bench_runtime_cliffs.cpp)
  target_compile_definitions(ogi_common_bench_runtime_cliffs PRIVATE
    OGI_CORO_REACTOR_TEST_HOOKS=1
    OGI_RUNTIME_TEST_HOOKS=1)
  target_link_libraries(ogi_common_bench_runtime_cliffs PRIVATE
    ogi::common ogi_test_options)

  # Manual Phase 23 aggregate proof. The runner uses only fixed caller-backed
  # samples after seal, reports every named runtime budget as TSV, and exposes
  # native trace windows for steady, overload, and snapshot-reader proof.
  add_executable(ogi_common_bench_runtime_observability EXCLUDE_FROM_ALL
    bench/bench_runtime_observability.cpp)
  target_compile_definitions(ogi_common_bench_runtime_observability PRIVATE
    OGI_RUNTIME_TEST_HOOKS=1)
  target_link_libraries(ogi_common_bench_runtime_observability PRIVATE
    ogi::common ogi_test_options)

  # Manual Phase 20 before/after harness. Test-only counters expose chain-list
  # rescans and hash probes, while page hooks make multiword search starts and
  # scan work visible without adding production storage or branches.
  add_executable(ogi_common_bench_runtime_asymptotics EXCLUDE_FROM_ALL
    bench/bench_runtime_asymptotics.cpp)
  target_compile_definitions(ogi_common_bench_runtime_asymptotics PRIVATE
    OGI_CHAIN_TEST_BLOCK_LIMIT_BYTES=4096
    OGI_CONTAINER_OBSERVABILITY=1
    OGI_TEST_PAGE_ALLOCATOR_HOOKS=1)
  target_link_libraries(ogi_common_bench_runtime_asymptotics PRIVATE
    ogi::common ogi_test_options)

  # Manual Phase 21 scalar/SIMD decision harness. The frozen scalar target is
  # intentionally free of probe observability so instrumentation does not
  # dominate the small-map or short-cluster measurements.
  add_executable(ogi_common_bench_hash_probe_decision EXCLUDE_FROM_ALL
    bench/bench_hash_probe_decision.cpp)
  target_compile_definitions(ogi_common_bench_hash_probe_decision PRIVATE
    OGI_CONTAINER_OBSERVABILITY=0)
  target_link_libraries(ogi_common_bench_hash_probe_decision PRIVATE
    ogi::common ogi_test_options)

  # Manual, non-qualification CDRA experiment. The distinct target prefix is
  # intentional: this prototype is outside the frozen native release benchmark
  # manifest while release work remains deferred.
  add_executable(ogi_cdra_benchmark EXCLUDE_FROM_ALL
    bench/bench_cdra.cpp)
  target_compile_definitions(ogi_cdra_benchmark PRIVATE
    OGI_CHAIN_ALLOCATOR_DEBUG=0
    OGI_CONTAINER_OBSERVABILITY=0
    OGI_TEST_PAGE_ALLOCATOR_HOOKS=1)
  target_link_libraries(ogi_cdra_benchmark PRIVATE
    ogi::common ogi_cdra_experiment ogi_test_options)

  foreach(cdra_leaf_shift IN ITEMS 14 12)
    add_executable(ogi_cdra_revision_benchmark_${cdra_leaf_shift} EXCLUDE_FROM_ALL
      bench/bench_cdra_revision.cpp)
    target_compile_definitions(ogi_cdra_revision_benchmark_${cdra_leaf_shift}
      PRIVATE
        OGI_CDRA_BENCH_LEAF_SHIFT=${cdra_leaf_shift}
        OGI_CHAIN_ALLOCATOR_DEBUG=0
        OGI_CONTAINER_OBSERVABILITY=0
        OGI_TEST_PAGE_ALLOCATOR_HOOKS=1)
    target_link_libraries(ogi_cdra_revision_benchmark_${cdra_leaf_shift} PRIVATE
      ogi::common ogi_cdra_experiment ogi_test_options)
  endforeach()

  foreach(cdra_leaf_shift IN ITEMS 14 12)
    add_executable(ogi_cdra_planned_builder_benchmark_${cdra_leaf_shift}
      EXCLUDE_FROM_ALL bench/bench_cdra_planned_builder.cpp)
    target_compile_definitions(
      ogi_cdra_planned_builder_benchmark_${cdra_leaf_shift} PRIVATE
        OGI_CDRA_BUILDER_BENCH_LEAF_SHIFT=${cdra_leaf_shift}
        OGI_CHAIN_ALLOCATOR_DEBUG=0
        OGI_CONTAINER_OBSERVABILITY=0
        OGI_TEST_PAGE_ALLOCATOR_HOOKS=1)
    target_link_libraries(
      ogi_cdra_planned_builder_benchmark_${cdra_leaf_shift} PRIVATE
        ogi::common ogi_cdra_experiment ogi_test_options)
  endforeach()

  foreach(cdra_leaf_shift IN ITEMS 14 12)
    add_executable(ogi_cdra_topology_benchmark_${cdra_leaf_shift}
      EXCLUDE_FROM_ALL bench/bench_cdra_topology.cpp)
    target_compile_definitions(
      ogi_cdra_topology_benchmark_${cdra_leaf_shift} PRIVATE
        OGI_CDRA_TOPOLOGY_BENCH_LEAF_SHIFT=${cdra_leaf_shift}
        OGI_TEST_PAGE_ALLOCATOR_HOOKS=1)
    target_link_libraries(
      ogi_cdra_topology_benchmark_${cdra_leaf_shift} PRIVATE
        ogi::common ogi_cdra_experiment ogi_test_options)
  endforeach()

  foreach(cdra_leaf_shift IN ITEMS 14 12)
    add_executable(ogi_cdra_builder_fast_path_benchmark_${cdra_leaf_shift}
      EXCLUDE_FROM_ALL bench/bench_cdra_builder_fast_path.cpp)
    target_compile_definitions(
      ogi_cdra_builder_fast_path_benchmark_${cdra_leaf_shift} PRIVATE
        OGI_CDRA_TOPOLOGY_BENCH_LEAF_SHIFT=${cdra_leaf_shift}
        OGI_TEST_PAGE_ALLOCATOR_HOOKS=1)
    target_link_libraries(
      ogi_cdra_builder_fast_path_benchmark_${cdra_leaf_shift} PRIVATE
        ogi::common ogi_cdra_experiment ogi_test_options)
  endforeach()

  foreach(cdra_leaf_shift IN ITEMS 14 12)
    add_executable(ogi_cdra_builder_teardown_benchmark_${cdra_leaf_shift}
      EXCLUDE_FROM_ALL bench/bench_cdra_builder_teardown.cpp)
    target_compile_definitions(
      ogi_cdra_builder_teardown_benchmark_${cdra_leaf_shift} PRIVATE
        OGI_CDRA_TOPOLOGY_BENCH_LEAF_SHIFT=${cdra_leaf_shift}
        OGI_TEST_PAGE_ALLOCATOR_HOOKS=1)
    target_link_libraries(
      ogi_cdra_builder_teardown_benchmark_${cdra_leaf_shift} PRIVATE
        ogi::common ogi_cdra_experiment ogi_test_options)
  endforeach()

  foreach(cdra_leaf_shift IN ITEMS 14 12)
    add_executable(ogi_cdra_builder_segment_teardown_benchmark_${cdra_leaf_shift}
      EXCLUDE_FROM_ALL
        bench/bench_cdra_builder_segment_teardown.cpp
        bench/bench_cdra_builder_segment_teardown_opaque.cpp)
    target_compile_definitions(
      ogi_cdra_builder_segment_teardown_benchmark_${cdra_leaf_shift} PRIVATE
        OGI_CDRA_TOPOLOGY_BENCH_LEAF_SHIFT=${cdra_leaf_shift}
        OGI_TEST_PAGE_ALLOCATOR_HOOKS=1)
    target_link_libraries(
      ogi_cdra_builder_segment_teardown_benchmark_${cdra_leaf_shift} PRIVATE
        ogi::common ogi_cdra_experiment ogi_test_options)
  endforeach()

  foreach(cdra_leaf_shift IN ITEMS 14 12)
    add_executable(ogi_cdra_builder_empty_release_benchmark_${cdra_leaf_shift}
      EXCLUDE_FROM_ALL bench/bench_cdra_builder_empty_release.cpp)
    target_compile_definitions(
      ogi_cdra_builder_empty_release_benchmark_${cdra_leaf_shift} PRIVATE
        OGI_CDRA_TOPOLOGY_BENCH_LEAF_SHIFT=${cdra_leaf_shift}
        OGI_TEST_PAGE_ALLOCATOR_HOOKS=1)
    target_link_libraries(
      ogi_cdra_builder_empty_release_benchmark_${cdra_leaf_shift} PRIVATE
        ogi::common ogi_cdra_experiment ogi_test_options)
  endforeach()

  foreach(cdra_leaf_shift IN ITEMS 14 12)
    add_executable(
      ogi_cdra_builder_explicit_abandon_benchmark_${cdra_leaf_shift}
      EXCLUDE_FROM_ALL bench/bench_cdra_builder_empty_release.cpp)
    target_compile_definitions(
      ogi_cdra_builder_explicit_abandon_benchmark_${cdra_leaf_shift} PRIVATE
        OGI_CDRA_TOPOLOGY_BENCH_LEAF_SHIFT=${cdra_leaf_shift}
        OGI_CDRA_BUILDER_EXPLICIT_ABANDON=1
        OGI_TEST_PAGE_ALLOCATOR_HOOKS=1)
    target_link_libraries(
      ogi_cdra_builder_explicit_abandon_benchmark_${cdra_leaf_shift} PRIVATE
        ogi::common ogi_cdra_experiment ogi_test_options)
  endforeach()

  # Retained control and code-generation guard from the stopped suffix-trim
  # experiment.  The candidate-only source branch remains evidence but is not
  # exposed as a build target after production restoration.
  foreach(cdra_leaf_shift IN ITEMS 14 12)
    add_executable(ogi_cdra_builder_suffix_trim_guard_${cdra_leaf_shift}
      EXCLUDE_FROM_ALL bench/bench_cdra_builder_suffix_trim.cpp)
    target_compile_definitions(
      ogi_cdra_builder_suffix_trim_guard_${cdra_leaf_shift} PRIVATE
        OGI_CDRA_TOPOLOGY_BENCH_LEAF_SHIFT=${cdra_leaf_shift}
        OGI_TEST_PAGE_ALLOCATOR_HOOKS=1)
    target_link_libraries(
      ogi_cdra_builder_suffix_trim_guard_${cdra_leaf_shift} PRIVATE
        ogi::common ogi_cdra_experiment ogi_test_options)
  endforeach()

  # Retained control and code-generation guard from the stopped exact-tail
  # carve experiment. The candidate-only branch is evidence, not a target.
  foreach(cdra_leaf_shift IN ITEMS 14 12)
    add_executable(ogi_cdra_builder_exact_tail_carve_guard_${cdra_leaf_shift}
      EXCLUDE_FROM_ALL bench/bench_cdra_builder_exact_tail_carve.cpp)
    target_compile_definitions(
      ogi_cdra_builder_exact_tail_carve_guard_${cdra_leaf_shift} PRIVATE
        OGI_CDRA_TOPOLOGY_BENCH_LEAF_SHIFT=${cdra_leaf_shift}
        OGI_TEST_PAGE_ALLOCATOR_HOOKS=1)
    target_link_libraries(
      ogi_cdra_builder_exact_tail_carve_guard_${cdra_leaf_shift} PRIVATE
        ogi::common ogi_cdra_experiment ogi_test_options)
  endforeach()

  # Retained control and code-generation guard from the stopped detachable-tail
  # experiment. The candidate-only branch is evidence, not a build target.
  foreach(cdra_leaf_shift IN ITEMS 14 12)
    add_executable(ogi_cdra_builder_detachable_tail_guard_${cdra_leaf_shift}
      EXCLUDE_FROM_ALL bench/bench_cdra_builder_detachable_tail.cpp)
    target_compile_definitions(
      ogi_cdra_builder_detachable_tail_guard_${cdra_leaf_shift} PRIVATE
        OGI_CDRA_TOPOLOGY_BENCH_LEAF_SHIFT=${cdra_leaf_shift}
        OGI_CDRA_BUILDER_DETACHABLE_TAIL=0
        OGI_TEST_PAGE_ALLOCATOR_HOOKS=1)
    target_link_libraries(
      ogi_cdra_builder_detachable_tail_guard_${cdra_leaf_shift} PRIVATE
        ogi::common ogi_cdra_experiment ogi_test_options)
  endforeach()

  foreach(cdra_leaf_shift IN ITEMS 14 12)
    add_executable(ogi_cdra_quiescent_release_ticket_guard_${cdra_leaf_shift}
      EXCLUDE_FROM_ALL bench/bench_cdra_quiescent_release_ticket.cpp)
    target_compile_definitions(
      ogi_cdra_quiescent_release_ticket_guard_${cdra_leaf_shift} PRIVATE
        OGI_CDRA_TOPOLOGY_BENCH_LEAF_SHIFT=${cdra_leaf_shift}
        OGI_CDRA_QUIESCENT_RELEASE_TICKET=0
        OGI_TEST_PAGE_ALLOCATOR_HOOKS=1)
    target_link_libraries(
      ogi_cdra_quiescent_release_ticket_guard_${cdra_leaf_shift} PRIVATE
        ogi::common ogi_cdra_experiment ogi_test_options)
  endforeach()

  # Retained control and code-generation guard from the stopped caller-compiled
  # experiment. The candidate-only source branch remains reproducible evidence
  # but is not exposed as a build target after production restoration.
  foreach(cdra_leaf_shift IN ITEMS 14 12)
    add_executable(ogi_cdra_caller_compiled_guard_${cdra_leaf_shift}
      EXCLUDE_FROM_ALL bench/bench_cdra_caller_compiled.cpp)
    target_compile_definitions(
      ogi_cdra_caller_compiled_guard_${cdra_leaf_shift} PRIVATE
        OGI_CDRA_TOPOLOGY_BENCH_LEAF_SHIFT=${cdra_leaf_shift}
        OGI_CDRA_CALLER_COMPILED=0
        OGI_CHAIN_ALLOCATOR_DEBUG=0
        OGI_CONTAINER_OBSERVABILITY=0
        OGI_TEST_PAGE_ALLOCATOR_HOOKS=1)
    target_link_libraries(
      ogi_cdra_caller_compiled_guard_${cdra_leaf_shift} PRIVATE
        ogi::common ogi_cdra_experiment ogi_test_options)
  endforeach()

  # Retained macro-disabled control from the stopped phase-recycle experiment.
  # Candidate-only sources remain reproducible evidence but are not exposed as
  # build targets after production restoration.
  foreach(cdra_leaf_shift IN ITEMS 14 12)
    add_executable(ogi_cdra_phase_recycle_guard_${cdra_leaf_shift}
      EXCLUDE_FROM_ALL bench/bench_cdra_phase_recycle.cpp)
    target_compile_definitions(
      ogi_cdra_phase_recycle_guard_${cdra_leaf_shift} PRIVATE
        OGI_CDRA_TOPOLOGY_BENCH_LEAF_SHIFT=${cdra_leaf_shift}
        OGI_CDRA_PHASE_RECYCLE=0
        OGI_CHAIN_ALLOCATOR_DEBUG=0
        OGI_CONTAINER_OBSERVABILITY=0
        OGI_TEST_PAGE_ALLOCATOR_HOOKS=1)
    target_link_libraries(
      ogi_cdra_phase_recycle_guard_${cdra_leaf_shift} PRIVATE
        ogi::common ogi_cdra_experiment ogi_test_options)
  endforeach()

  # Frozen macro-disabled control for the caller-compiled heterogeneous phase
  # experiment.  The candidate target is added only after this guard is hashed.
  foreach(cdra_leaf_shift IN ITEMS 14 12)
    add_executable(ogi_cdra_heterogeneous_phase_guard_${cdra_leaf_shift}
      EXCLUDE_FROM_ALL bench/bench_cdra_heterogeneous_phase.cpp)
    target_compile_definitions(
      ogi_cdra_heterogeneous_phase_guard_${cdra_leaf_shift} PRIVATE
        OGI_CDRA_TOPOLOGY_BENCH_LEAF_SHIFT=${cdra_leaf_shift}
        OGI_CDRA_HETEROGENEOUS_PHASE=0
        OGI_CHAIN_ALLOCATOR_DEBUG=0
        OGI_CONTAINER_OBSERVABILITY=0
        OGI_TEST_PAGE_ALLOCATOR_HOOKS=1)
    target_link_libraries(
      ogi_cdra_heterogeneous_phase_guard_${cdra_leaf_shift} PRIVATE
        ogi::common ogi_cdra_experiment ogi_test_options)
  endforeach()

  # Frozen macro-disabled control for the allocator-agnostic compiled storage
  # phase experiment.  Candidate targets are added only after these guards are
  # independently built and hashed.
  foreach(storage_phase_shift IN ITEMS 14 12)
    add_executable(ogi_compiled_storage_phase_guard_${storage_phase_shift}
      EXCLUDE_FROM_ALL bench/bench_compiled_storage_phase.cpp)
    target_compile_definitions(
      ogi_compiled_storage_phase_guard_${storage_phase_shift} PRIVATE
        OGI_COMPILED_STORAGE_PHASE_LEAF_SHIFT=${storage_phase_shift}
        OGI_COMPILED_STORAGE_PHASE=0
        OGI_CHAIN_ALLOCATOR_DEBUG=0
        OGI_CONTAINER_OBSERVABILITY=0)
    target_link_libraries(
      ogi_compiled_storage_phase_guard_${storage_phase_shift} PRIVATE
        ogi::common ogi_cdra_experiment ogi_test_options)
  endforeach()

  # Frozen macro-disabled control for the compiled group-batched lifetime
  # experiment. Candidate targets are added only after these guards are hashed.
  foreach(group_phase_shift IN ITEMS 14 12)
    add_executable(ogi_compiled_group_phase_guard_${group_phase_shift}
      EXCLUDE_FROM_ALL bench/bench_compiled_group_phase.cpp)
    target_compile_definitions(
      ogi_compiled_group_phase_guard_${group_phase_shift} PRIVATE
        OGI_COMPILED_GROUP_PHASE_LEAF_SHIFT=${group_phase_shift}
        OGI_COMPILED_GROUP_PHASE=0
        OGI_CHAIN_ALLOCATOR_DEBUG=0
        OGI_CONTAINER_OBSERVABILITY=0)
    target_link_libraries(
      ogi_compiled_group_phase_guard_${group_phase_shift} PRIVATE
        ogi::common ogi_cdra_experiment ogi_test_options)
  endforeach()

  # Frozen macro-disabled control for the whole-recipe heterogeneous lifetime
  # experiment. Candidate targets are added only after these guards are hashed.
  foreach(recipe_transaction_shift IN ITEMS 14 12)
    add_executable(ogi_compiled_recipe_transaction_guard_${recipe_transaction_shift}
      EXCLUDE_FROM_ALL bench/bench_compiled_recipe_transaction.cpp)
    target_compile_definitions(
      ogi_compiled_recipe_transaction_guard_${recipe_transaction_shift} PRIVATE
        OGI_COMPILED_RECIPE_TRANSACTION_LEAF_SHIFT=${recipe_transaction_shift}
        OGI_COMPILED_RECIPE_TRANSACTION=0
        OGI_CHAIN_ALLOCATOR_DEBUG=0
        OGI_CONTAINER_OBSERVABILITY=0)
    target_link_libraries(
      ogi_compiled_recipe_transaction_guard_${recipe_transaction_shift} PRIVATE
        ogi::common ogi_cdra_experiment ogi_test_options)
  endforeach()

  # Frozen macro-disabled control for compile-time compression of repeated
  # heterogeneous motifs. Candidate targets are added only after these guards
  # are independently built and hashed.
  foreach(motif_transaction_shift IN ITEMS 14 12)
    add_executable(ogi_compiled_motif_transaction_guard_${motif_transaction_shift}
      EXCLUDE_FROM_ALL bench/bench_compiled_motif_transaction.cpp)
    target_compile_definitions(
      ogi_compiled_motif_transaction_guard_${motif_transaction_shift} PRIVATE
        OGI_COMPILED_MOTIF_TRANSACTION_LEAF_SHIFT=${motif_transaction_shift}
        OGI_COMPILED_MOTIF_TRANSACTION=0
        OGI_CHAIN_ALLOCATOR_DEBUG=0
        OGI_CONTAINER_OBSERVABILITY=0)
    target_link_libraries(
      ogi_compiled_motif_transaction_guard_${motif_transaction_shift} PRIVATE
        ogi::common ogi_cdra_experiment ogi_test_options)
  endforeach()

  # Longer-window, scheduler-observed controls for the precommitted repeated
  # motif measurement confirmation. Candidate targets remain absent until the
  # confirmation protocol and these guards have been frozen independently.
  foreach(motif_confirmation_shift IN ITEMS 14 12)
    add_executable(ogi_compiled_motif_confirmation_guard_${motif_confirmation_shift}
      EXCLUDE_FROM_ALL bench/bench_compiled_motif_confirmation.cpp)
    target_compile_definitions(
      ogi_compiled_motif_confirmation_guard_${motif_confirmation_shift} PRIVATE
        OGI_COMPILED_MOTIF_TRANSACTION_LEAF_SHIFT=${motif_confirmation_shift}
        OGI_COMPILED_MOTIF_TRANSACTION=0
        OGI_CHAIN_ALLOCATOR_DEBUG=0
        OGI_CONTAINER_OBSERVABILITY=0)
    target_link_libraries(
      ogi_compiled_motif_confirmation_guard_${motif_confirmation_shift} PRIVATE
        ogi::common ogi_cdra_experiment ogi_test_options)
  endforeach()

  foreach(cdra_leaf_shift IN ITEMS 14 12)
    add_executable(ogi_cdra_composite_benchmark_${cdra_leaf_shift} EXCLUDE_FROM_ALL
      bench/bench_cdra_composite.cpp)
    target_compile_definitions(ogi_cdra_composite_benchmark_${cdra_leaf_shift}
      PRIVATE
        OGI_CDRA_BENCH_LEAF_SHIFT=${cdra_leaf_shift}
        OGI_CHAIN_ALLOCATOR_DEBUG=0
        OGI_CONTAINER_OBSERVABILITY=0
        OGI_TEST_PAGE_ALLOCATOR_HOOKS=1)
    target_link_libraries(ogi_cdra_composite_benchmark_${cdra_leaf_shift} PRIVATE
      ogi::common ogi_cdra_experiment ogi_test_options)
  endforeach()

  if(OGI_ENABLE_STDLIB_BASELINES)
    set(OGI_BENCH_BASELINE_HASH "std" CACHE STRING
      "Hash-table baseline for ogi_common_bench_alloc_baselines (std or external)")
    set_property(CACHE OGI_BENCH_BASELINE_HASH PROPERTY STRINGS std external)
    if(NOT OGI_BENCH_BASELINE_HASH STREQUAL "std" AND
       NOT OGI_BENCH_BASELINE_HASH STREQUAL "external")
      message(FATAL_ERROR
        "Unsupported OGI_BENCH_BASELINE_HASH='${OGI_BENCH_BASELINE_HASH}'. "
        "Expected std or external.")
    endif()

    # Hosted baselines are explicitly opt-in, excluded from the default build,
    # never installed, and deliberately outside dependency-evidence targets.
    add_library(ogi_common_bench_alloc_baselines_ogi OBJECT
      bench/bench_alloc_baselines.cpp)
    set_target_properties(ogi_common_bench_alloc_baselines_ogi PROPERTIES
      EXCLUDE_FROM_ALL TRUE)
    target_compile_definitions(ogi_common_bench_alloc_baselines_ogi PRIVATE
      OGI_CHAIN_ALLOCATOR_DEBUG=1
      OGI_CONTAINER_OBSERVABILITY=1
      OGI_BENCH_BASELINE_HASH_HAS_EXTERNAL=0)
    target_link_libraries(ogi_common_bench_alloc_baselines_ogi PRIVATE
      ogi::common ogi_test_options)

    add_library(ogi_common_bench_alloc_baselines_std OBJECT
      bench/bench_alloc_baselines_std.cpp)
    set_target_properties(ogi_common_bench_alloc_baselines_std PROPERTIES
      EXCLUDE_FROM_ALL TRUE)
    target_compile_definitions(ogi_common_bench_alloc_baselines_std PRIVATE
      OGI_BENCH_BASELINE_HASH_HAS_EXTERNAL=0)
    target_link_libraries(ogi_common_bench_alloc_baselines_std PRIVATE
      ogi_test_options)

    add_executable(ogi_common_bench_alloc_baselines EXCLUDE_FROM_ALL
      $<TARGET_OBJECTS:ogi_common_bench_alloc_baselines_ogi>
      $<TARGET_OBJECTS:ogi_common_bench_alloc_baselines_std>)
    target_link_libraries(ogi_common_bench_alloc_baselines PRIVATE
      ogi::common ogi_test_options)

    set(_ogi_stdlib_baseline_properties
      "ogi.exclude=$<TARGET_PROPERTY:ogi_common_bench_alloc_baselines_ogi,EXCLUDE_FROM_ALL>\n")
    string(APPEND _ogi_stdlib_baseline_properties
      "std.exclude=$<TARGET_PROPERTY:ogi_common_bench_alloc_baselines_std,EXCLUDE_FROM_ALL>\n"
      "binary.exclude=$<TARGET_PROPERTY:ogi_common_bench_alloc_baselines,EXCLUDE_FROM_ALL>\n")
    file(GENERATE
      OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/stdlib-baseline-properties.txt"
      CONTENT "${_ogi_stdlib_baseline_properties}")
    unset(_ogi_stdlib_baseline_properties)
  endif()
endif()

if(BUILD_TESTING AND OGI_BUILD_IO)
  ogi_add_test_executable(common ogi_common_test_stdio_row
    test/test_stdio_row.cpp ogi::io)
  target_link_options(ogi_common_test_stdio_row PRIVATE
    "LINKER:--wrap=fprintf" "LINKER:--wrap=fputc"
    "LINKER:--wrap=fflush" "LINKER:--wrap=fclose")
  set_tests_properties(common.test_stdio_row PROPERTIES TIMEOUT 120)
endif()

# EXTERNAL ADDITIVE FRAGMENT ONLY: ROOT applies after all-three source-first
# and independent original-test review. Existing common/CMakeLists.txt held.
if(BUILD_TESTING)
  ogi_add_test_executable(common ogi_common_test_c_string_build
    test/test_c_string_build.cpp ogi::core)
endif()
# EXTERNAL ORIGINAL TEST REGISTRATION ONLY; NOT APPLIED OR EXECUTED.
# ROOT appends after all-three source-first and independent original peer;
# the local canonical original commit precedes original compilation/runtime.
if(BUILD_TESTING AND OGI_BUILD_NATURAL)
  ogi_add_test_executable(common ogi_common_test_bounded_natural
    test/test_bounded_natural.cpp ogi::natural)
  if(OGI_SANITIZER_EFFECTIVE STREQUAL "none" AND CMAKE_BUILD_TYPE STREQUAL "Release")
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME common.test_natural_package
      COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test/test_natural_package.py"
        --source "${PROJECT_SOURCE_DIR}"
        --consumer "${CMAKE_CURRENT_SOURCE_DIR}/test/natural-package-consumer"
        --work-root "${CMAKE_CURRENT_BINARY_DIR}/natural-package-evidence"
        --compiler "${CMAKE_CXX_COMPILER}" --cmake "${CMAKE_COMMAND}"
        --generator Ninja --jobs 2)
    set_tests_properties(common.test_natural_package PROPERTIES
      TIMEOUT 1800 LABELS "common;package")
  endif()
endif()

# C282/App314 independent scalar natural workspace planning originals.
# Append only after the complete reviewed production SOURCE-FIRST prefix.
if(BUILD_TESTING AND OGI_BUILD_NATURAL)
  ogi_add_test_executable(common ogi_common_test_natural_size_plan
    test/test_natural_size_plan.cpp ogi::natural)
  set_tests_properties(common.test_natural_size_plan PROPERTIES TIMEOUT 60)
endif()

# C283/App315 independent recoverable decimal-byte formatter originals.
# Keep the existing hosted formatter qualification policy; no guard bypass.
if(BUILD_TESTING AND NOT OGI_STRICT_RUNTIME)
  ogi_add_test_executable(common ogi_common_test_try_format_decimal_u64
    test/test_try_format_decimal_u64.cpp ogi::common)
  set_tests_properties(common.test_try_format_decimal_u64 PROPERTIES TIMEOUT 60)
endif()

# C284/App316 independent pure-capacity originals. ROOT applies only after the
# reviewed all-three production SOURCE-FIRST prefix, and commits before runtime.
if(BUILD_TESTING)
  ogi_add_test_executable(common ogi_common_test_capacity_plan
    test/test_capacity_plan.cpp ogi::core)
  set_tests_properties(common.test_capacity_plan PROPERTIES TIMEOUT 60)
endif()

# C290/App322 independent scalar multiplication original.
if(BUILD_TESTING AND OGI_BUILD_NATURAL)
  ogi_add_test_executable(common ogi_common_test_natural_scalar_multiply
    test/test_natural_scalar_multiply.cpp ogi::natural)
  set_tests_properties(common.test_natural_scalar_multiply PROPERTIES TIMEOUT 60)
endif()

# Independent U293 sparse-row literal/event original.
if(BUILD_TESTING AND OGI_BUILD_NATURAL)
  ogi_add_test_executable(common ogi_common_test_natural_sparse_rows
    test/test_natural_sparse_rows.cpp ogi::natural)
  set_tests_properties(common.test_natural_sparse_rows PROPERTIES TIMEOUT 60)
endif()

# U296 independent original: ROOT appends only after all four reviewed
# production source-first commits, then commits original before runtime.
if(BUILD_TESTING)
  ogi_add_test_executable(common ogi_common_test_storage_geometry
    test/test_storage_geometry.cpp ogi::core)
endif()

# libogi/common/CMakeLists.txt -- append under the existing test infrastructure.
if(BUILD_TESTING AND OGI_BUILD_IO)
  ogi_add_test_executable(common ogi_common_test_read_fd
    test/test_read_fd.cpp ogi::io)
  target_link_options(ogi_common_test_read_fd PRIVATE "LINKER:--wrap=read")
  set_tests_properties(common.test_read_fd PROPERTIES TIMEOUT 120)
endif()

# U298 independent original. Root appends with the reviewed original after
# all-four production source-first, then locally commits before build/runtime.
if(BUILD_TESTING AND OGI_BUILD_NATURAL)
  ogi_add_test_executable(common ogi_common_test_storage_geometry_adoptions
    test/test_storage_geometry_adoptions.cpp ogi::natural)
  set_tests_properties(common.test_storage_geometry_adoptions PROPERTIES TIMEOUT 60)
endif()
if(BUILD_TESTING)
  ogi_add_test_executable(common ogi_common_test_heap_sort_in_place
    test/test_heap_sort_in_place.cpp ogi::core)
  set_tests_properties(common.test_heap_sort_in_place PROPERTIES TIMEOUT 60)
endif()

# C314 independently authored affected originals.

if(BUILD_TESTING AND OGI_BUILD_IO)
  ogi_add_test_executable(common ogi_common_test_owned_buffered_fd_sink
    test/test_owned_buffered_fd_sink.cpp ogi::io)
  target_link_options(ogi_common_test_owned_buffered_fd_sink PRIVATE
    "LINKER:--wrap=open" "LINKER:--wrap=write" "LINKER:--wrap=close")
  set_tests_properties(common.test_owned_buffered_fd_sink PROPERTIES TIMEOUT 120)
endif()

if(BUILD_TESTING)
  ogi_add_test_executable(common ogi_common_test_owned_object_array
    test/test_owned_object_array.cpp ogi::core)
  set_tests_properties(common.test_owned_object_array PROPERTIES TIMEOUT 120)
endif()


if(BUILD_TESTING AND OGI_BUILD_IO)
  ogi_add_test_executable(common ogi_common_test_owned_readonly_file
    test/test_owned_readonly_file.cpp ogi::io)
  target_link_options(ogi_common_test_owned_readonly_file PRIVATE
    "LINKER:--wrap=open" "LINKER:--wrap=fstat" "LINKER:--wrap=mmap"
    "LINKER:--wrap=munmap" "LINKER:--wrap=close" "LINKER:--wrap=malloc")
  set_tests_properties(common.test_owned_readonly_file PROPERTIES TIMEOUT 180)
endif()

# Independent U317 original; Root installs after reviewed source-first.
if(BUILD_TESTING AND OGI_BUILD_IO)
  ogi_add_test_executable(common ogi_common_test_protobuf_reader
    test/test_protobuf_reader.cpp ogi::io)
  target_link_options(ogi_common_test_protobuf_reader PRIVATE
    "LINKER:--wrap=malloc" "LINKER:--wrap=calloc" "LINKER:--wrap=realloc")
  set_tests_properties(common.test_protobuf_reader PROPERTIES TIMEOUT 60)
endif()

# C318 independently authored affected originals.
if(BUILD_TESTING AND OGI_BUILD_NATURAL)
  ogi_add_test_executable(common ogi_common_test_owned_natural
    test/test_owned_natural.cpp ogi::natural)
  set_tests_properties(common.test_owned_natural PROPERTIES TIMEOUT 180)
endif()

# C319 independent temporary-directory lifecycle original.
if(BUILD_TESTING AND OGI_BUILD_IO)
  ogi_add_test_executable(common ogi_common_test_owned_temporary_directory
    test/test_owned_temporary_directory.cpp ogi::io)
  target_link_options(ogi_common_test_owned_temporary_directory PRIVATE
    "LINKER:--wrap=mkdtemp" "LINKER:--wrap=open" "LINKER:--wrap=fstat"
    "LINKER:--wrap=lstat" "LINKER:--wrap=close" "LINKER:--wrap=rmdir")
  set_tests_properties(common.test_owned_temporary_directory PROPERTIES TIMEOUT 120)
endif()

# C320 independent bounded binary transport laws.
if(BUILD_TESTING AND OGI_BUILD_IO)
  ogi_add_test_executable(common ogi_common_test_binary_cursor
    test/test_binary_cursor.cpp ogi::io)
  target_link_options(ogi_common_test_binary_cursor PRIVATE
    "LINKER:--wrap=malloc" "LINKER:--wrap=calloc" "LINKER:--wrap=realloc"
    "LINKER:--wrap=aligned_alloc" "LINKER:--wrap=posix_memalign")
  set_tests_properties(common.test_binary_cursor PROPERTIES TIMEOUT 120)
endif()

if(BUILD_TESTING AND OGI_BUILD_MEMORY)
  ogi_add_test_executable(common ogi_common_test_owned_aligned_region
    test/test_owned_aligned_region.cpp ogi::memory)
  set_tests_properties(common.test_owned_aligned_region PROPERTIES TIMEOUT 120)
endif()

# C322 independent reference-count laws and lifetime/concurrency observations.
if(BUILD_TESTING)
  ogi_add_test_executable(common ogi_common_test_intrusive_ref_count
    test/test_intrusive_ref_count.cpp ogi::core)
  target_link_libraries(ogi_common_test_intrusive_ref_count PRIVATE Threads::Threads)
  target_link_options(ogi_common_test_intrusive_ref_count PRIVATE
    "LINKER:--wrap=malloc" "LINKER:--wrap=calloc" "LINKER:--wrap=realloc"
    "LINKER:--wrap=free" "LINKER:--wrap=aligned_alloc" "LINKER:--wrap=posix_memalign")
  set_tests_properties(common.test_intrusive_ref_count PROPERTIES TIMEOUT 120)
endif()

# C323 independently authored public prepared-output lifecycle/copy original.
if(BUILD_TESTING AND OGI_BUILD_IO)
  ogi_add_test_executable(common ogi_common_test_prepared_output
    test/test_prepared_output.cpp ogi::io)
  target_link_options(ogi_common_test_prepared_output PRIVATE
    "LINKER:--wrap=open" "LINKER:--wrap=mkstemp"
    "LINKER:--wrap=read" "LINKER:--wrap=write"
    "LINKER:--wrap=fstat" "LINKER:--wrap=fcntl" "LINKER:--wrap=lstat"
    "LINKER:--wrap=fchmod" "LINKER:--wrap=close"
    "LINKER:--wrap=link" "LINKER:--wrap=unlink")
  set_tests_properties(common.test_prepared_output PROPERTIES TIMEOUT 120)
endif()

if(BUILD_TESTING)
  ogi_add_test_executable(common ogi_common_test_intrusive_owner
    test/test_intrusive_owner.cpp ogi::core)
  target_link_libraries(ogi_common_test_intrusive_owner PRIVATE Threads::Threads)
  target_link_options(ogi_common_test_intrusive_owner PRIVATE
    "LINKER:--wrap=malloc" "LINKER:--wrap=calloc" "LINKER:--wrap=realloc"
    "LINKER:--wrap=free" "LINKER:--wrap=aligned_alloc" "LINKER:--wrap=posix_memalign")
  set_tests_properties(common.test_intrusive_owner PROPERTIES TIMEOUT 120)
endif()

# C327 independently authored backing-owner and adapter contracts.
if(BUILD_TESTING AND TARGET ogi_memory)
  ogi_add_test_executable(common ogi_common_test_owned_byte_storage_original
    test/test_owned_byte_storage_original.cpp ogi::memory)
  set_tests_properties(common.test_owned_byte_storage_original PROPERTIES TIMEOUT 120)
endif()
if(BUILD_TESTING AND TARGET ogi_natural)
  ogi_add_test_executable(common ogi_common_test_natural_backing_owner
    test/test_natural_backing_owner.cpp ogi::natural)
  set_tests_properties(common.test_natural_backing_owner PROPERTIES TIMEOUT 120)
endif()
# External independent U329 original. Root alone installs this fragment and
# commits reviewed originals before compiling or executing them.
if(BUILD_TESTING AND OGI_BUILD_IO)
  ogi_add_test_executable(common ogi_common_test_bounded_readonly_mapping_original
    test/test_bounded_readonly_mapping_original.cpp ogi::io)
  target_link_options(ogi_common_test_bounded_readonly_mapping_original PRIVATE
    "LINKER:--wrap=open" "LINKER:--wrap=fstat" "LINKER:--wrap=mmap"
    "LINKER:--wrap=munmap" "LINKER:--wrap=close"
    "LINKER:--wrap=malloc" "LINKER:--wrap=calloc" "LINKER:--wrap=realloc"
    "LINKER:--wrap=aligned_alloc" "LINKER:--wrap=posix_memalign")
  set_tests_properties(common.test_bounded_readonly_mapping_original PROPERTIES
    TIMEOUT 180 RUN_SERIAL TRUE)
endif()

# C333 independent entering-macro state and actual header-order checks.
if(BUILD_TESTING)
ogi_add_test_executable(common ogi_common_test_u333_header_order
  test/c333_u/test_u333_header_order.cpp ogi::core)
target_sources(ogi_common_test_u333_header_order PRIVATE
  test/c333_u/u333_stdint_first.cpp
  test/c333_u/u333_absent_first.cpp
  test/c333_u/u333_custom_first.cpp
  test/c333_u/u333_mixed_first.cpp)
# Root obtains the actual registered CTest name from configuration; this is a
# target proposal, not an asserted discovered test listing or qualification.
endif()

# C354 public-contract binary fragment Original, reviewed before Root runtime.
if(BUILD_TESTING)
  ogi_add_test_executable(common ogi_byte_build354_original
    test/byte_build354_original.cpp ogi::core common.byte_build354_original)
  target_compile_options(ogi_byte_build354_original PRIVATE -nostdinc++ -fno-exceptions -fno-rtti)
  set_tests_properties(common.byte_build354_original PROPERTIES RUN_SERIAL TRUE)
endif()
