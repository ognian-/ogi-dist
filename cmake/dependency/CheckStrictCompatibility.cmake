cmake_minimum_required(VERSION 3.31)

foreach(_required IN ITEMS SOURCE_DIR BINARY_DIR CXX GENERATED_INCLUDE)
  if(NOT DEFINED ${_required})
    message(FATAL_ERROR "CheckStrictCompatibility.cmake requires ${_required}")
  endif()
endforeach()

set(_probe_dir "${BINARY_DIR}/strict-compatibility-probes")
file(REMOVE_RECURSE "${_probe_dir}")
file(MAKE_DIRECTORY "${_probe_dir}")

set(_flags
  -std=c++26 -freflection -nostdinc++ -fno-exceptions -fno-rtti
  -DOGI_STRICT_RUNTIME=1 -D_GNU_SOURCE
  "-I${SOURCE_DIR}/cppmagic/include"
  "-I${SOURCE_DIR}/common/include"
  "-I${GENERATED_INCLUDE}")

function(_ogi_expect_strict_failure name diagnostic)
  execute_process(
    COMMAND "${CXX}" ${_flags} ${ARGN}
            -fsyntax-only
            "${SOURCE_DIR}/cmake/dependency/negative/${name}.cpp"
    RESULT_VARIABLE _result
    OUTPUT_VARIABLE _stdout
    ERROR_VARIABLE _stderr)
  file(WRITE "${_probe_dir}/${name}.txt" "${_stdout}${_stderr}")
  if(_result EQUAL 0)
    message(FATAL_ERROR "${name} unexpectedly compiled in strict mode")
  endif()
  if(NOT "${_stdout}${_stderr}" MATCHES "${diagnostic}")
    message(FATAL_ERROR
      "${name} failed without the required '${diagnostic}' diagnostic:\n"
      "${_stdout}${_stderr}")
  endif()
endfunction()

_ogi_expect_strict_failure(strict-throw-policy
  "capi::throw_policy requires ogi::hosted")
_ogi_expect_strict_failure(strict-exception-capture
  "CoroTraits")
_ogi_expect_strict_failure(strict-throwing-queue
  "throwing queue construction requires ogi::hosted")
_ogi_expect_strict_failure(strict-global-allocation
  "make_unique")
_ogi_expect_strict_failure(strict-nonlockfree-atomic
  "always_lock_free_atomic")
_ogi_expect_strict_failure(strict-hosted-mix
  "strict and hosted C\\+\\+ runtime policies are mutually exclusive"
  -DOGI_HOSTED_CXX_RUNTIME=1)

file(WRITE "${_probe_dir}/summary.json"
  "{\n"
  "  \"schema\": 1,\n"
  "  \"negative_probes\": 6,\n"
  "  \"unexpected_successes\": 0,\n"
  "  \"diagnostic_mismatches\": 0\n"
  "}\n")

message(STATUS
  "Strict hosted-compatibility boundary passed six negative probes")
