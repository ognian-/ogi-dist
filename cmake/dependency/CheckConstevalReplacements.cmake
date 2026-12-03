cmake_minimum_required(VERSION 3.31)

foreach(_required IN ITEMS SOURCE_DIR BINARY_DIR CXX)
  if(NOT DEFINED ${_required})
    message(FATAL_ERROR "CheckConstevalReplacements.cmake requires ${_required}")
  endif()
endforeach()

set(_probe_dir "${BINARY_DIR}/consteval-replacement-probes")
file(REMOVE_RECURSE "${_probe_dir}")
file(MAKE_DIRECTORY "${_probe_dir}")

set(_common_flags
  -std=c++26
  -freflection
  -nostdinc++
  -fno-exceptions
  -fno-rtti
  "-I${SOURCE_DIR}/cppmagic/include")

file(WRITE "${_probe_dir}/positive.cpp" [=[
#include <optional>
#include <string>
#include <vector>

consteval int replacement_probe() {
  std::vector<int> values;
  values.push_back(3);
  values.push_back(5);
  std::string text{"o"};
  text += 'k';
  std::optional<int> value{values[0] + values[1]};
  return text.size() == 2 && value.has_value() ? *value : 0;
}

static_assert(replacement_probe() == 8);
int main() { return 0; }
]=])

execute_process(
  COMMAND "${CXX}" ${_common_flags} -c "${_probe_dir}/positive.cpp"
          -o "${_probe_dir}/positive.o"
  RESULT_VARIABLE _positive_result
  OUTPUT_VARIABLE _positive_stdout
  ERROR_VARIABLE _positive_stderr)
if(NOT _positive_result EQUAL 0)
  message(FATAL_ERROR
    "Consteval replacement positive probe failed:\n${_positive_stdout}${_positive_stderr}")
endif()

set(_negative_vector [=[
#include <vector>
int main() { std::vector<int> value; value.push_back(1); return value[0]; }
]=])
set(_negative_string [=[
#include <string>
int main() { std::string value{"runtime"}; return value.empty(); }
]=])
set(_negative_optional [=[
#include <optional>
int main() { std::optional<int> value{7}; return *value; }
]=])

foreach(_kind IN ITEMS vector string optional)
  file(WRITE "${_probe_dir}/negative-${_kind}.cpp" "${_negative_${_kind}}")
  execute_process(
    COMMAND "${CXX}" ${_common_flags}
            -c "${_probe_dir}/negative-${_kind}.cpp"
            -o "${_probe_dir}/negative-${_kind}.o"
    RESULT_VARIABLE _negative_result
    OUTPUT_VARIABLE _negative_stdout
    ERROR_VARIABLE _negative_stderr)
  if(_negative_result EQUAL 0)
    message(FATAL_ERROR
      "Runtime std::${_kind} replacement probe unexpectedly compiled")
  endif()
  set(_negative_output "${_negative_stdout}${_negative_stderr}")
  if(NOT _negative_output MATCHES "consteval-only")
    message(FATAL_ERROR
      "Runtime std::${_kind} failed for an unexpected reason:\n${_negative_output}")
  endif()
  file(WRITE "${_probe_dir}/negative-${_kind}.diagnostic.txt"
    "${_negative_output}")
endforeach()

message(STATUS
  "Consteval replacements passed one positive and three compile-fail probes")
