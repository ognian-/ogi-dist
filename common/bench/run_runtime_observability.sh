#!/bin/sh

set -eu

if [ "$#" -lt 2 ] || [ "$#" -gt 5 ]; then
  echo "usage: $0 BINARY OUTPUT_STEM[.tsv] [PAIRS] [CPUSET] [SECONDS]" >&2
  exit 2
fi

binary_argument=$1
output_argument=$2
pairs=${3:-15}
cpuset=${4:-0,2,4,6,8}
seconds=${5:-60}
script_dir=$(CDPATH= cd "$(dirname "$0")" && pwd)
repo_root=$(CDPATH= cd "$script_dir/../.." && pwd)
analysis_script=$script_dir/analyze_runtime_observability.awk
structural_script=$script_dir/validate_runtime_observability.awk
benchmark_source=$script_dir/bench_runtime_observability.cpp

case $output_argument in
  *.tsv) output_stem_argument=${output_argument%.tsv} ;;
  *) output_stem_argument=$output_argument ;;
esac
if [ -z "$output_stem_argument" ]; then
  echo "OUTPUT_STEM must not be empty" >&2
  exit 2
fi
output_directory=$(CDPATH= cd "$(dirname "$output_stem_argument")" && pwd) || {
  echo "OUTPUT_STEM directory must already exist" >&2
  exit 2
}
output_stem=$output_directory/$(basename "$output_stem_argument")
output=${output_stem}.tsv
manifest_output=${output_stem}-manifest.tsv
trace_output=${output_stem}-trace.tsv
analysis_output=${output_stem}-summary.tsv
structural_output=${output_stem}-structural.tsv
expected_output_stem=$repo_root/common/bench/results/phase23-runtime-observability
if [ "$output_stem" != "$expected_output_stem" ]; then
  echo "qualifying OUTPUT_STEM must be $expected_output_stem" >&2
  exit 2
fi

if [ ! -x "$binary_argument" ]; then
  echo "benchmark binary must exist and be executable" >&2
  exit 2
fi
binary=$(readlink -f "$binary_argument") || {
  echo "benchmark binary path cannot be resolved" >&2
  exit 2
}
for artifact in "$output" "$manifest_output" "$trace_output" \
                "$analysis_output" "$structural_output"; do
  if [ "$artifact" = "$binary" ] || [ "$artifact" = "$analysis_script" ] ||
      [ "$artifact" = "$structural_script" ] ||
      [ "$artifact" = "$benchmark_source" ] ||
      [ "$artifact" = "$script_dir/run_runtime_observability.sh" ]; then
    echo "OUTPUT_STEM artifacts must not overwrite benchmark or harness inputs" >&2
    exit 2
  fi
done

if [ ! -r "$analysis_script" ]; then
  echo "analysis script is missing: $analysis_script" >&2
  exit 2
fi

if [ ! -r "$structural_script" ]; then
  echo "structural validation script is missing: $structural_script" >&2
  exit 2
fi

if [ ! -r "$benchmark_source" ]; then
  echo "benchmark source is missing: $benchmark_source" >&2
  exit 2
fi

case $pairs in
  ''|*[!0-9]*|0)
    echo "PAIRS must be a positive integer" >&2
    exit 2
    ;;
esac

if [ "$pairs" -ne 15 ]; then
  echo "PAIRS must start at exactly 15; unstable pairs extend internally" >&2
  exit 2
fi

case $seconds in
  ''|*[!0-9]*|0)
    echo "SECONDS must be a positive integer" >&2
    exit 2
    ;;
esac
if [ "$seconds" -ne 60 ]; then
  echo "SECONDS must be exactly 60 for a qualifying run" >&2
  exit 2
fi

case $cpuset in
  ''|*[!0-9,-]*)
    echo "CPUSET must contain only CPU numbers, commas, and ranges" >&2
    exit 2
    ;;
esac
measured_cpus=$(printf '%s\n' "$cpuset" | awk '
  {
    part_count = split($0, part, ",")
    for (i = 1; i <= part_count; ++i) {
      range_count = split(part[i], range, "-")
      if (range_count < 1 || range_count > 2 || range[1] !~ /^[0-9]+$/ ||
          (range_count == 2 && range[2] !~ /^[0-9]+$/))
        exit 1
      first = range[1] + 0
      last = range_count == 2 ? range[2] + 0 : first
      if (last < first) exit 1
      for (cpu = first; cpu <= last; ++cpu)
        if (!seen[cpu]++) print cpu
    }
  }
') || {
  echo "CPUSET is not a canonical list of CPUs and ascending ranges" >&2
  exit 2
}
if [ -z "$measured_cpus" ] || ! taskset -c "$cpuset" true; then
  echo "CPUSET must select available CPUs" >&2
  exit 2
fi
measured_cpu_count=$(printf '%s\n' "$measured_cpus" | awk 'END { print NR }')
if [ "$measured_cpu_count" -lt 5 ]; then
  echo "CPUSET must provide at least five CPUs for the main, peer, reactor, and two compute threads" >&2
  exit 2
fi
selected_thread_sibling_groups=
for measured_cpu in $measured_cpus; do
  measured_core_siblings=$(sed -n '1p' \
    "/sys/devices/system/cpu/cpu${measured_cpu}/topology/core_cpus_list" \
    2>/dev/null || true)
  measured_thread_siblings=$(sed -n '1p' \
    "/sys/devices/system/cpu/cpu${measured_cpu}/topology/thread_siblings_list" \
    2>/dev/null || true)
  if [ -z "$measured_core_siblings" ] ||
     [ -z "$measured_thread_siblings" ]; then
    echo "CPUSET topology is unavailable for CPU $measured_cpu" >&2
    exit 2
  fi
  case "|$selected_thread_sibling_groups|" in
    *"|$measured_thread_siblings|"*)
      echo "CPUSET must not contain sibling SMT threads" >&2
      exit 2
      ;;
  esac
  if [ -n "$selected_thread_sibling_groups" ]; then
    selected_thread_sibling_groups="${selected_thread_sibling_groups}|"
  fi
  selected_thread_sibling_groups="${selected_thread_sibling_groups}${measured_thread_siblings}"
done

LC_ALL=C
export LC_ALL

source_head=$(git -C "$repo_root" rev-parse HEAD 2>/dev/null) || {
  echo "runner must execute from a Git checkout" >&2
  exit 2
}
source_tree=$(git -C "$repo_root" rev-parse 'HEAD^{tree}')
source_status=$(git -C "$repo_root" status --porcelain=v1 \
  --untracked-files=all)
if [ -n "$source_status" ]; then
  echo "qualifying runtime-observability runs require a clean source tree" >&2
  exit 2
fi
source_status_sha256=$(printf '%s' "$source_status" | sha256sum |
  awk '{print $1}')

benchmark_source_blob=$(git -C "$repo_root" hash-object \
  common/bench/bench_runtime_observability.cpp)
benchmark_head_blob=$(git -C "$repo_root" rev-parse \
  "$source_head:common/bench/bench_runtime_observability.cpp")
runner_source_blob=$(git -C "$repo_root" hash-object \
  common/bench/run_runtime_observability.sh)
runner_head_blob=$(git -C "$repo_root" rev-parse \
  "$source_head:common/bench/run_runtime_observability.sh")
analysis_source_blob=$(git -C "$repo_root" hash-object \
  common/bench/analyze_runtime_observability.awk)
analysis_head_blob=$(git -C "$repo_root" rev-parse \
  "$source_head:common/bench/analyze_runtime_observability.awk")
structural_source_blob=$(git -C "$repo_root" hash-object \
  common/bench/validate_runtime_observability.awk)
structural_head_blob=$(git -C "$repo_root" rev-parse \
  "$source_head:common/bench/validate_runtime_observability.awk")
if [ "$benchmark_source_blob" != "$benchmark_head_blob" ] ||
    [ "$runner_source_blob" != "$runner_head_blob" ] ||
    [ "$analysis_source_blob" != "$analysis_head_blob" ] ||
    [ "$structural_source_blob" != "$structural_head_blob" ]; then
  echo "benchmark/runner/analyzer sources do not match source_head" >&2
  exit 2
fi

benchmark_source_sha256=$(sha256sum "$benchmark_source" | awk '{print $1}')
runner_source_sha256=$(sha256sum "$script_dir/run_runtime_observability.sh" |
  awk '{print $1}')
analysis_source_sha256=$(sha256sum "$analysis_script" | awk '{print $1}')
structural_source_sha256=$(sha256sum "$structural_script" | awk '{print $1}')

build_type=unavailable
compiler_flags=unavailable
profile_flags=unavailable
cmake_sysroot=unavailable
cmake_sysroot_compile=unavailable
cmake_sysroot_link=unavailable
cmake_generator=unavailable
cmake_home_directory=unavailable
target_compiler_flags=unavailable
target_defines=unavailable
target_includes=unavailable
target_compile_command=unavailable
binary_directory=$(CDPATH= cd "$(dirname "$binary")" && pwd)
build_root=
probe_directory=$binary_directory
while [ "$probe_directory" != / ]; do
  if [ -r "$probe_directory/CMakeCache.txt" ]; then
    build_root=$probe_directory
    break
  fi
  probe_directory=$(dirname "$probe_directory")
done
if [ -z "$build_root" ]; then
  echo "benchmark binary is not beneath a configured CMake build tree" >&2
  exit 2
fi
cache=$build_root/CMakeCache.txt
preconfigured_home=$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' "$cache" |
  sed -n '1p')
if [ -z "$preconfigured_home" ] ||
    [ "$(CDPATH= cd "$preconfigured_home" && pwd -P)" != "$repo_root" ]; then
  echo "CMake build tree was configured from a different source checkout" >&2
  exit 2
fi
canonical_binary=$build_root/common/ogi_common_bench_runtime_observability
if [ ! -x "$canonical_binary" ] ||
    [ "$(readlink -f "$canonical_binary")" != "$binary" ]; then
  echo "BINARY must be the canonical runtime-observability CMake target" >&2
  exit 2
fi
echo "phase23: rebuilding canonical runtime-observability target" >&2
if ! cmake --build "$build_root" \
    --target ogi_common_bench_runtime_observability; then
  echo "failed to rebuild the runtime-observability target" >&2
  exit 2
fi
if [ ! -x "$binary" ]; then
  echo "canonical runtime-observability target is not executable" >&2
  exit 2
fi

# Read every recorded build fact after CMake has had the opportunity to
# regenerate the target. The following hashes therefore bind the executable
# to the metadata actually used by this preflight build.
configured_compiler=$(sed -n 's/^CMAKE_CXX_COMPILER:[^=]*=//p' "$cache" |
  sed -n '1p')
if [ -z "$configured_compiler" ] || [ ! -x "$configured_compiler" ]; then
  echo "CMake cache does not name an executable C++ compiler" >&2
  exit 2
fi
compiler=$(readlink -f "$configured_compiler")
configured_build_type=$(sed -n 's/^CMAKE_BUILD_TYPE:[^=]*=//p' "$cache" |
  sed -n '1p')
if [ -n "$configured_build_type" ]; then build_type=$configured_build_type; fi
if [ "$build_type" != Release ]; then
  echo "qualifying runtime-observability runs require a Release binary" >&2
  exit 2
fi
configured_flags=$(sed -n 's/^CMAKE_CXX_FLAGS:[^=]*=//p' "$cache" |
  sed -n '1p')
if [ -n "$configured_flags" ]; then compiler_flags=$configured_flags; fi
profile_name=$(printf '%s' "$build_type" | tr '[:lower:]' '[:upper:]')
configured_profile_flags=$(sed -n \
  "s/^CMAKE_CXX_FLAGS_${profile_name}:[^=]*=//p" "$cache" | sed -n '1p')
if [ -n "$configured_profile_flags" ]; then
  profile_flags=$configured_profile_flags
fi
configured_sysroot=$(sed -n 's/^CMAKE_SYSROOT:[^=]*=//p' "$cache" |
  sed -n '1p')
if [ -n "$configured_sysroot" ]; then cmake_sysroot=$configured_sysroot; fi
configured_sysroot_compile=$(sed -n \
  's/^CMAKE_SYSROOT_COMPILE:[^=]*=//p' "$cache" | sed -n '1p')
if [ -n "$configured_sysroot_compile" ]; then
  cmake_sysroot_compile=$configured_sysroot_compile
fi
configured_sysroot_link=$(sed -n \
  's/^CMAKE_SYSROOT_LINK:[^=]*=//p' "$cache" | sed -n '1p')
if [ -n "$configured_sysroot_link" ]; then
  cmake_sysroot_link=$configured_sysroot_link
fi
configured_generator=$(sed -n 's/^CMAKE_GENERATOR:INTERNAL=//p' "$cache" |
  sed -n '1p')
if [ -n "$configured_generator" ]; then cmake_generator=$configured_generator; fi
configured_home=$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' "$cache" |
  sed -n '1p')
if [ -n "$configured_home" ]; then
  cmake_home_directory=$(CDPATH= cd "$configured_home" && pwd -P)
fi
if [ "$cmake_home_directory" != "$repo_root" ]; then
  echo "CMake build tree was configured from a different source checkout" >&2
  exit 2
fi
configured_sanitizer=$(sed -n 's/^OGI_SANITIZER:[^=]*=//p' "$cache" |
  sed -n '1p')
configured_sanitizer_effective=$(sed -n \
  's/^OGI_SANITIZER_EFFECTIVE:[^=]*=//p' "$cache" | sed -n '1p')
if [ "$configured_sanitizer" != none ] ||
    [ "$configured_sanitizer_effective" != none ]; then
  echo "qualifying runtime-observability runs require both sanitizer settings to be none" >&2
  exit 2
fi
cmake_cache_sha256=$(sha256sum "$cache" | awk '{print $1}')
binary_sha256=$(sha256sum "$binary" | awk '{print $1}')
compiler_sha256=$(sha256sum "$compiler" | awk '{print $1}')
compiler_sysroot_raw=$("$compiler" -print-sysroot 2>/dev/null || true)
compiler_sysroot=$compiler_sysroot_raw
if [ -z "$compiler_sysroot" ]; then compiler_sysroot=native-default; fi
compiler_linker=$(
  "$compiler" -print-prog-name=ld 2>/dev/null | sed -n '1p'
)
case $compiler_linker in
  */*) linker=$(readlink -f "$compiler_linker" 2>/dev/null || true) ;;
  *) linker=$(command -v "$compiler_linker" 2>/dev/null || true) ;;
esac
if [ -z "$linker" ] || [ ! -x "$linker" ]; then
  echo "configured compiler did not resolve an executable linker" >&2
  exit 2
fi
linker_sha256=$(sha256sum "$linker" | awk '{print $1}')
started_utc=$(date -u '+%Y-%m-%dT%H:%M:%SZ')

target_metadata=$binary_directory/CMakeFiles/ogi_common_bench_runtime_observability.dir
compile_commands=$build_root/compile_commands.json
target_flags=$target_metadata/flags.make
target_link=$target_metadata/link.txt
target_object=$target_metadata/bench/bench_runtime_observability.cpp.o
compile_commands_sha256=unavailable
if [ ! -r "$target_flags" ] || [ ! -r "$target_link" ] ||
    [ ! -r "$target_object" ]; then
  echo "required target flags, link, or object metadata is missing" >&2
  exit 2
fi
if [ -r "$compile_commands" ]; then
  compile_commands_sha256=$(sha256sum "$compile_commands" | awk '{print $1}')
  configured_compile_command=$(awk -v source="$benchmark_source" '
    /^[[:space:]]*"command":[[:space:]]*/ {
      command = $0
      sub(/^[^:]*:[[:space:]]*"/, "", command)
      sub(/",[[:space:]]*$/, "", command)
    }
    index($0, "\"file\": \"" source "\"") {
      print command
      exit
    }
  ' "$compile_commands")
  if [ -n "$configured_compile_command" ]; then
    target_compile_command=$configured_compile_command
  fi
fi
target_flags_sha256=$(sha256sum "$target_flags" | awk '{print $1}')
target_compiler_flags=$(sed -n 's/^CXX_FLAGS = //p' "$target_flags" |
  sed -n '1p')
target_defines=$(sed -n 's/^CXX_DEFINES = //p' "$target_flags" |
  sed -n '1p')
target_includes=$(sed -n 's/^CXX_INCLUDES = //p' "$target_flags" |
  sed -n '1p')
target_link_sha256=$(sha256sum "$target_link" | awk '{print $1}')
target_link_command=$(sed -n '1p' "$target_link")
if [ -z "$target_link_command" ]; then
  echo "target link command is empty" >&2
  exit 2
fi
target_object_sha256=$(sha256sum "$target_object" | awk '{print $1}')
if {
     printf '%s\n' "$target_compiler_flags"
     printf '%s\n' "$target_link_command"
   } | grep -Eiq -- '-fsanitize|lib(asan|tsan|ubsan|msan)' ||
   readelf -d "$binary" 2>/dev/null |
     grep -Eiq 'lib(asan|tsan|ubsan|msan)' ||
   readelf -Ws "$binary" 2>/dev/null |
     grep -Eq '__asan_|__tsan_|__ubsan_|__msan_'; then
  echo "qualifying runtime-observability target contains sanitizer instrumentation" >&2
  exit 2
fi
binary_build_id=$(readelf -n "$binary" 2>/dev/null |
  sed -n 's/^[[:space:]]*Build ID: //p' | sed -n '1p')
if [ -z "$binary_build_id" ]; then binary_build_id=unavailable; fi

benchmark_header=$(printf 'schema\trecord\tepoch\tname\tmetrics_enabled\titerations\telapsed_ns\toperations_per_second\tp50_ns\tp95_ns\tp99_ns\tcurrent\tcapacity\thigh_water\trejections\tfailures\tfallbacks\tplanned_capacity\tmargin\tbound\tviolations\tallocations\tdeallocations\tmaps\tunmaps\tadvice\tminor_faults\tmajor_faults\tmaximum_rss\tchecksum\tstatus\terror\tstage\tbudget\tlane\tfallback_lane\trecovered\tresource_mappings\tresource_syscalls\tmargin_percent')
temporary=$(mktemp "${TMPDIR:-/tmp}/ogi-runtime-observability.raw.XXXXXX")
invocation=$(mktemp \
  "${TMPDIR:-/tmp}/ogi-runtime-observability.invocation.XXXXXX")
manifest_temporary=$(mktemp \
  "${TMPDIR:-/tmp}/ogi-runtime-observability.manifest.XXXXXX")
trace_temporary=$(mktemp \
  "${TMPDIR:-/tmp}/ogi-runtime-observability.trace.XXXXXX")
analysis_temporary=$(mktemp \
  "${TMPDIR:-/tmp}/ogi-runtime-observability.summary.XXXXXX")
structural_temporary=$(mktemp \
  "${TMPDIR:-/tmp}/ogi-runtime-observability.structural.XXXXXX")
host_state_temporary=$(mktemp \
  "${TMPDIR:-/tmp}/ogi-runtime-observability.host-state.XXXXXX")
trap 'rm -f "$temporary" "$invocation" "$manifest_temporary" "$trace_temporary" "$analysis_temporary" "$structural_temporary" "$host_state_temporary"' EXIT HUP INT TERM

read_host_value() {
  if [ -r "$1" ]; then
    host_value=$(sed -n '1p' "$1")
    if [ -n "$host_value" ]; then
      printf '%s' "$host_value"
    else
      printf 'unavailable'
    fi
  else
    printf 'unavailable'
  fi
}

capture_host_state() {
  host_phase=$1
  printf 'load_average_%s\t%s\n' "$host_phase" \
    "$(read_host_value /proc/loadavg)" >>"$host_state_temporary"
  printf 'intel_no_turbo_%s\t%s\n' "$host_phase" \
    "$(read_host_value /sys/devices/system/cpu/intel_pstate/no_turbo)" \
    >>"$host_state_temporary"
  printf 'amd_boost_%s\t%s\n' "$host_phase" \
    "$(read_host_value /sys/devices/system/cpu/cpufreq/boost)" \
    >>"$host_state_temporary"
  for observed_cpu in $measured_cpus; do
    printf 'cpu_%s_core_siblings_%s\t%s\n' "$observed_cpu" "$host_phase" \
      "$(read_host_value \
          "/sys/devices/system/cpu/cpu${observed_cpu}/topology/core_cpus_list")" \
      >>"$host_state_temporary"
    printf 'cpu_%s_thread_siblings_%s\t%s\n' "$observed_cpu" "$host_phase" \
      "$(read_host_value \
          "/sys/devices/system/cpu/cpu${observed_cpu}/topology/thread_siblings_list")" \
      >>"$host_state_temporary"
    printf 'cpu_%s_governor_%s\t%s\n' "$observed_cpu" "$host_phase" \
      "$(read_host_value \
          "/sys/devices/system/cpu/cpu${observed_cpu}/cpufreq/scaling_governor")" \
      >>"$host_state_temporary"
    printf 'cpu_%s_current_frequency_khz_%s\t%s\n' \
      "$observed_cpu" "$host_phase" \
      "$(read_host_value \
          "/sys/devices/system/cpu/cpu${observed_cpu}/cpufreq/scaling_cur_freq")" \
      >>"$host_state_temporary"
  done
}

printf 'run\tvariant\tmode\t%s\n' "$benchmark_header" >"$temporary"
capture_host_state pre

capture() {
  run=$1
  variant=$2
  mode=$3
  shift 3
  echo "phase23: run=$run variant=$variant mode=$mode" >&2
  if ! taskset -c "$cpuset" "$binary" "$@" >"$invocation"; then
    echo "benchmark failed: run=$run variant=$variant mode=$mode" >&2
    exit 1
  fi
  actual_header=$(sed -n '1p' "$invocation")
  if [ "$actual_header" != "$benchmark_header" ]; then
    echo "unexpected benchmark schema: run=$run variant=$variant mode=$mode" >&2
    exit 1
  fi
  awk -v run="$run" -v variant="$variant" -v mode="$mode" \
    'NR > 1 { print run "\t" variant "\t" mode "\t" $0 }' \
    "$invocation" >>"$temporary"
}

validate_evidence() {
  awk -F '\t' '
    NR == 1 {
      if (NF != 43) {
        print "runtime-observability: invalid header width" > "/dev/stderr"
        failed = 1
      }
      next
    }
    NF != 43 || $4 != 1 || $34 != 1 {
      print "runtime-observability: rejected row " NR > "/dev/stderr"
      failed = 1
    }
    END { exit failed ? 1 : 0 }
  ' "$temporary"
}

validate_trace_evidence() {
  awk -F '\t' '
    BEGIN {
      window["seal_to_drain"] = 1
      window["overload_to_drain"] = 1
      window["snapshot_reader"] = 1
      count = split("syscall_entries prctl_markers mmap mremap brk madvise " \
                    "mlock mlock2 munlock munmap futex epoll_wait_family " \
                    "epoll_ctl", names, " ")
      for (i = 1; i <= count; ++i) call[names[i]] = 1
    }
    NR == 1 {
      if ($0 != "schema\twindow\tcall\tcount\tstatus") {
        print "runtime-observability: invalid trace header" > "/dev/stderr"
        failed = 1
      }
      next
    }
    NF != 5 || $1 != 1 || $4 !~ /^(0|[1-9][0-9]*)$/ || $5 != 1 {
      print "runtime-observability: rejected trace row " NR > "/dev/stderr"
      failed = 1
    }
    NR > 1 {
      if (!($2 in window) || !($3 in call) || seen[$2, $3]++) {
        print "runtime-observability: invalid/duplicate trace topology at " \
              "row " NR > "/dev/stderr"
        failed = 1
      }
    }
    END {
      if (NR != 40) {
        print "runtime-observability: trace artifact must contain 39 rows" \
              > "/dev/stderr"
        failed = 1
      }
      for (one_window in window)
        for (i = 1; i <= count; ++i)
          if (seen[one_window, names[i]] != 1) {
            print "runtime-observability: missing trace topology row" \
                  > "/dev/stderr"
            failed = 1
          }
      exit failed ? 1 : 0
    }
  ' "$trace_temporary"
}

run_structural_validation() {
  if ! awk -v expected_pairs="$actual_pairs" -f "$structural_script" \
      "$temporary" >"$structural_temporary"; then
    echo "runtime-observability structural validation failed" >&2
    exit 1
  fi
}

# Warmups exercise the identical representative path but remain outside the
# paired decision sample.
capture 0 metrics-off-warmup smoke smoke --metrics=off --seconds=1
capture 0 metrics-on-warmup smoke smoke --metrics=on --seconds=1
if ! awk -v smoke_only=1 -f "$structural_script" "$temporary" \
    >"$structural_temporary"; then
  echo "runtime-observability smoke structural validation failed" >&2
  exit 1
fi

run=1
while [ "$run" -le "$pairs" ]; do
  if [ $((run % 2)) -eq 1 ]; then
    capture "$run" metrics-off steady run --metrics=off "--seconds=$seconds"
    capture "$run" metrics-on steady run --metrics=on "--seconds=$seconds"
  else
    capture "$run" metrics-on steady run --metrics=on "--seconds=$seconds"
    capture "$run" metrics-off steady run --metrics=off "--seconds=$seconds"
  fi
  run=$((run + 1))
done

capture 0 snapshot-off-warmup snapshot snapshot --metrics=off --iterations=100000
capture 0 snapshot-on-warmup snapshot snapshot --metrics=on --iterations=100000
run=1
while [ "$run" -le "$pairs" ]; do
  if [ $((run % 2)) -eq 1 ]; then
    capture "$run" snapshot-off snapshot snapshot --metrics=off --iterations=100000
    capture "$run" snapshot-on snapshot snapshot --metrics=on --iterations=100000
  else
    capture "$run" snapshot-on snapshot snapshot --metrics=on --iterations=100000
    capture "$run" snapshot-off snapshot snapshot --metrics=off --iterations=100000
  fi
  run=$((run + 1))
done

capture 1 overload overload overload

printf 'schema\twindow\tcall\tcount\tstatus\n' >"$trace_temporary"
capture_trace() {
  variant=$1
  shift
  capture 1 "$variant" trace trace "$@"
  awk 'NR > 1 && $2 == "trace" {
         print $1 "\t" $3 "\t" $4 "\t" $6 "\t" $31
       }' "$invocation" >>"$trace_temporary"
}
capture_trace native-trace-steady --target=steady "--seconds=$seconds"
capture_trace native-trace-overload --target=overload
capture_trace native-trace-snapshot --target=snapshot --iterations=100000

validate_evidence
validate_trace_evidence
actual_pairs=$pairs
run_structural_validation
if ! awk -v expected_pairs="$actual_pairs" -f "$analysis_script" "$temporary" \
    >"$analysis_temporary"; then
  echo "runtime-observability analysis failed" >&2
  exit 1
fi

if [ "$actual_pairs" -lt 30 ] &&
    awk -F '\t' '$11 == "extend-to-30" { found = 1 }
                   END { exit found ? 0 : 1 }' "$analysis_temporary"; then
  echo "phase23: variability exceeds 3%; extending every pair to 30" >&2
  run=$((actual_pairs + 1))
  while [ "$run" -le 30 ]; do
    if [ $((run % 2)) -eq 1 ]; then
      capture "$run" metrics-off steady run --metrics=off "--seconds=$seconds"
      capture "$run" metrics-on steady run --metrics=on "--seconds=$seconds"
    else
      capture "$run" metrics-on steady run --metrics=on "--seconds=$seconds"
      capture "$run" metrics-off steady run --metrics=off "--seconds=$seconds"
    fi
    run=$((run + 1))
  done
  run=$((actual_pairs + 1))
  while [ "$run" -le 30 ]; do
    if [ $((run % 2)) -eq 1 ]; then
      capture "$run" snapshot-off snapshot snapshot --metrics=off --iterations=100000
      capture "$run" snapshot-on snapshot snapshot --metrics=on --iterations=100000
    else
      capture "$run" snapshot-on snapshot snapshot --metrics=on --iterations=100000
      capture "$run" snapshot-off snapshot snapshot --metrics=off --iterations=100000
    fi
    run=$((run + 1))
  done
  actual_pairs=30
  validate_evidence
  validate_trace_evidence
  run_structural_validation
  if ! awk -v expected_pairs="$actual_pairs" -f "$analysis_script" \
      "$temporary" >"$analysis_temporary"; then
    echo "extended runtime-observability analysis failed" >&2
    exit 1
  fi
fi

if ! awk -F '\t' '
    $2 == "steady" && $3 == "operations_per_second" &&
        $4 == "paired-on-over-off" {
      found = 1
      if ($11 != "pass") failed = 1
    }
    END { exit !found || failed ? 1 : 0 }
  ' "$analysis_temporary"; then
  echo "enabled observability throughput gate did not pass" >&2
  exit 1
fi
capture_host_state post

# Reject evidence collected while its source, executable, or build metadata
# changed underneath the long alternating run.
final_source_head=$(git -C "$repo_root" rev-parse HEAD)
final_source_tree=$(git -C "$repo_root" rev-parse 'HEAD^{tree}')
final_source_status=$(git -C "$repo_root" status --porcelain=v1 \
  --untracked-files=all)
compiler_sysroot_after=$("$compiler" -print-sysroot 2>/dev/null || true)
if [ "$final_source_head" != "$source_head" ] ||
    [ "$final_source_tree" != "$source_tree" ] ||
    [ -n "$final_source_status" ]; then
  echo "source checkout changed during runtime-observability collection" >&2
  exit 1
fi
if [ "$(sha256sum "$binary" | awk '{print $1}')" != "$binary_sha256" ] ||
    [ "$(sha256sum "$benchmark_source" | awk '{print $1}')" != \
      "$benchmark_source_sha256" ] ||
    [ "$(sha256sum "$script_dir/run_runtime_observability.sh" |
      awk '{print $1}')" != "$runner_source_sha256" ] ||
    [ "$(sha256sum "$analysis_script" | awk '{print $1}')" != \
      "$analysis_source_sha256" ] ||
    [ "$(sha256sum "$structural_script" | awk '{print $1}')" != \
      "$structural_source_sha256" ] ||
    [ "$(sha256sum "$compiler" | awk '{print $1}')" != \
      "$compiler_sha256" ] ||
    [ "$compiler_sysroot_after" != "$compiler_sysroot_raw" ] ||
    [ "$(sha256sum "$linker" | awk '{print $1}')" != "$linker_sha256" ] ||
    [ "$(sha256sum "$cache" | awk '{print $1}')" != \
      "$cmake_cache_sha256" ]; then
  echo "source, binary, analyzer, or CMake cache changed during collection" >&2
  exit 1
fi
if [ "$(sha256sum "$target_flags" | awk '{print $1}')" != \
    "$target_flags_sha256" ]; then
  echo "target compile metadata changed during collection" >&2
  exit 1
fi
if [ "$(sha256sum "$target_link" | awk '{print $1}')" != \
    "$target_link_sha256" ]; then
  echo "target link metadata changed during collection" >&2
  exit 1
fi
if [ "$(sha256sum "$target_object" | awk '{print $1}')" != \
    "$target_object_sha256" ]; then
  echo "benchmark object changed during collection" >&2
  exit 1
fi
if [ "$compile_commands_sha256" != unavailable ] &&
    [ "$(sha256sum "$compile_commands" | awk '{print $1}')" != \
      "$compile_commands_sha256" ]; then
  echo "compile command database changed during collection" >&2
  exit 1
fi

completed_utc=$(date -u '+%Y-%m-%dT%H:%M:%SZ')
raw_output_sha256=$(sha256sum "$temporary" | awk '{print $1}')
trace_output_sha256=$(sha256sum "$trace_temporary" | awk '{print $1}')
analysis_output_sha256=$(sha256sum "$analysis_temporary" | awk '{print $1}')
structural_output_sha256=$(sha256sum "$structural_temporary" | awk '{print $1}')

{
  printf 'schema\t1\n'
  printf 'utc\t%s\n' "$completed_utc"
  printf 'started_utc\t%s\n' "$started_utc"
  printf 'completed_utc\t%s\n' "$completed_utc"
  printf 'binary_argument\t%s\n' "$binary_argument"
  printf 'binary\t%s\n' "$binary"
  printf 'binary_sha256\t%s\n' "$binary_sha256"
  printf 'binary_build_id\t%s\n' "$binary_build_id"
  printf 'binary_bytes\t'
  wc -c <"$binary" | tr -d ' '
  printf 'build_target\togi_common_bench_runtime_observability\n'
  printf 'preflight_build_status\tpass\n'
  printf 'source_head\t%s\n' "$source_head"
  printf 'source_tree\t%s\n' "$source_tree"
  printf 'source_clean\tyes\n'
  printf 'source_status_sha256\t%s\n' "$source_status_sha256"
  printf 'benchmark_source_git_blob\t%s\n' "$benchmark_source_blob"
  printf 'benchmark_source_sha256\t%s\n' "$benchmark_source_sha256"
  printf 'runner_source_git_blob\t%s\n' "$runner_source_blob"
  printf 'runner_source_sha256\t%s\n' "$runner_source_sha256"
  printf 'analysis_source_git_blob\t%s\n' "$analysis_source_blob"
  printf 'analysis_source_sha256\t%s\n' "$analysis_source_sha256"
  printf 'structural_source_git_blob\t%s\n' "$structural_source_blob"
  printf 'structural_source_sha256\t%s\n' "$structural_source_sha256"
  printf 'phase23_baseline\tef25422\n'
  printf 'requested_pairs\t%s\n' "$pairs"
  printf 'pairs\t%s\n' "$actual_pairs"
  printf 'cpuset\t%s\n' "$cpuset"
  printf 'seconds\t%s\n' "$seconds"
  printf 'measured_affinity\t%s\n' "$cpuset"
  printf 'runner_affinity\t'
  taskset -pc $$ 2>/dev/null | sed 's/^[^:]*: *//' ||
    printf 'unavailable\n'
  printf 'uname\t'
  uname -a
  printf 'libc\t'
  ldd --version 2>&1 | sed -n '1p' || printf 'unavailable\n'
  printf 'compiler\t'
  "$compiler" --version 2>/dev/null | sed -n '1p' || printf 'unavailable\n'
  printf 'compiler_path\t%s\n' "$compiler"
  printf 'compiler_sha256\t%s\n' "$compiler_sha256"
  printf 'build_type\t%s\n' "$build_type"
  printf 'ogi_sanitizer\t%s\n' "$configured_sanitizer"
  printf 'ogi_sanitizer_effective\t%s\n' \
    "$configured_sanitizer_effective"
  printf 'compiler_flags\t%s\n' "$compiler_flags"
  printf 'profile_flags\t%s\n' "$profile_flags"
  printf 'target_compiler_flags\t%s\n' "$target_compiler_flags"
  printf 'target_defines\t%s\n' "$target_defines"
  printf 'target_includes\t%s\n' "$target_includes"
  printf 'target_compile_command\t%s\n' "$target_compile_command"
  printf 'target_link_command\t%s\n' "$target_link_command"
  printf 'compiler_sysroot\t%s\n' "$compiler_sysroot"
  printf 'cmake_sysroot\t%s\n' "$cmake_sysroot"
  printf 'cmake_sysroot_compile\t%s\n' "$cmake_sysroot_compile"
  printf 'cmake_sysroot_link\t%s\n' "$cmake_sysroot_link"
  printf 'cmake_build_root\t%s\n' "$build_root"
  printf 'cmake_home_directory\t%s\n' "$cmake_home_directory"
  printf 'cmake_generator\t%s\n' "$cmake_generator"
  printf 'cmake_cache_sha256\t%s\n' "$cmake_cache_sha256"
  printf 'compile_commands_sha256\t%s\n' "$compile_commands_sha256"
  printf 'target_flags_sha256\t%s\n' "$target_flags_sha256"
  printf 'target_link_sha256\t%s\n' "$target_link_sha256"
  printf 'target_object_sha256\t%s\n' "$target_object_sha256"
  printf 'target_triple\t'
  "$compiler" -dumpmachine 2>/dev/null | sed -n '1p' ||
    printf 'unavailable\n'
  printf 'linker_path\t%s\n' "$linker"
  printf 'linker_sha256\t%s\n' "$linker_sha256"
  printf 'binutils\t'
  "$linker" --version 2>/dev/null | sed -n '1p' ||
    printf 'unavailable\n'
  printf 'cmake\t'
  cmake --version 2>/dev/null | sed -n '1p' || printf 'unavailable\n'
  printf 'cpu_model\t'
  sed -n 's/^model name[[:space:]]*: */&/p' /proc/cpuinfo 2>/dev/null |
    sed -n '1p' || printf 'unavailable\n'
  printf 'cpu_microcode\t'
  sed -n 's/^microcode[[:space:]]*: */&/p' /proc/cpuinfo 2>/dev/null |
    sed -n '1p' || printf 'unavailable\n'
  printf 'online_cpus\t'
  sed -n '1p' /sys/devices/system/cpu/online 2>/dev/null ||
    printf 'unavailable\n'
  printf 'numa_nodes\t'
  sed -n '1p' /sys/devices/system/node/online 2>/dev/null ||
    printf 'unavailable\n'
  sed -n 'p' "$host_state_temporary"
  printf 'kernel_cmdline\t'
  sed -n '1p' /proc/cmdline 2>/dev/null || printf 'unavailable\n'
  printf 'raw_output\t%s\n' "$output"
  printf 'raw_output_sha256\t%s\n' "$raw_output_sha256"
  printf 'trace_output\t%s\n' "$trace_output"
  printf 'trace_output_sha256\t%s\n' "$trace_output_sha256"
  printf 'summary_output\t%s\n' "$analysis_output"
  printf 'summary_output_sha256\t%s\n' "$analysis_output_sha256"
  printf 'structural_output\t%s\n' "$structural_output"
  printf 'structural_output_sha256\t%s\n' "$structural_output_sha256"
  printf 'trace_status\tpass\n'
  printf 'structural_status\tpass\n'
  printf 'performance_status\tpass\n'
} >"$manifest_temporary"

mv "$temporary" "$output"
mv "$trace_temporary" "$trace_output"
mv "$analysis_temporary" "$analysis_output"
mv "$structural_temporary" "$structural_output"
mv "$manifest_temporary" "$manifest_output"
rm -f "$invocation" "$host_state_temporary"
trap - EXIT HUP INT TERM
