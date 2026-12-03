#!/bin/sh
set -eu
export LC_ALL=C

if [ "$#" -lt 3 ] || [ "$#" -gt 6 ]; then
  echo "usage: $0 BASELINE_BINARY CANDIDATE_BINARY OUTPUT [PAIRS] [PRODUCER_CPU] [WORKER_CPU]" >&2
  exit 2
fi

baseline_binary=$1
candidate_binary=$2
output=$3
pairs=${4:-15}
producer_cpu=${5:-0}
worker_cpu=${6:-2}

case $pairs in
  ''|*[!0-9]*) echo "PAIRS must be an integer" >&2; exit 2 ;;
esac
if [ "$pairs" -ne 15 ]; then
  echo "E5 collection starts with exactly 15 pairs and extends unstable modes internally" >&2
  exit 2
fi
case $producer_cpu:$worker_cpu in
  *[!0-9:]*|:*) echo "CPU identifiers must be nonnegative integers" >&2; exit 2 ;;
esac
if [ "$producer_cpu" -eq "$worker_cpu" ]; then
  echo "producer and worker CPUs must be distinct" >&2
  exit 2
fi
producer_siblings=$(sed -n '1p' \
  "/sys/devices/system/cpu/cpu${producer_cpu}/topology/thread_siblings_list" \
  2>/dev/null || true)
worker_siblings=$(sed -n '1p' \
  "/sys/devices/system/cpu/cpu${worker_cpu}/topology/thread_siblings_list" \
  2>/dev/null || true)
if [ -z "$producer_siblings" ] || [ -z "$worker_siblings" ] ||
   [ "$producer_siblings" = "$worker_siblings" ]; then
  echo "producer and worker must be online, non-SMT-sibling CPUs" >&2
  exit 2
fi
if [ ! -x "$baseline_binary" ] || [ ! -x "$candidate_binary" ]; then
  echo "both benchmark binaries must be executable" >&2
  exit 2
fi
baseline_binary=$(readlink -f "$baseline_binary")
candidate_binary=$(readlink -f "$candidate_binary")

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
analyzer=$script_dir/analyze_runtime_wse_e5.awk
if [ ! -f "$analyzer" ]; then
  echo "missing E5 analyzer: $analyzer" >&2
  exit 2
fi
source_head=$(git -C "$repo_root" rev-parse HEAD)
source_status=$(git -C "$repo_root" status --porcelain=v1 --untracked-files=all)
if [ -n "$source_status" ]; then
  echo "qualifying E5 runs require a clean candidate source tree" >&2
  exit 2
fi
source_status_sha=$(printf '%s' "$source_status" | sha256sum | awk '{print $1}')

binary_build_root() {
  search_dir=$(CDPATH= cd -- "$(dirname -- "$1")" && pwd)
  while [ "$search_dir" != / ]; do
    if [ -f "$search_dir/CMakeCache.txt" ]; then
      printf '%s\n' "$search_dir"
      return 0
    fi
    search_dir=$(dirname -- "$search_dir")
  done
  return 1
}

cache_value() {
  sed -n "s|^$2:[^=]*=||p" "$1/CMakeCache.txt" | sed -n '1p'
}

manifest_value() {
  if [ -n "$1" ]; then
    printf '%s' "$1"
  else
    printf unavailable
  fi
}

baseline_build=$(binary_build_root "$baseline_binary") || {
  echo "cannot locate baseline CMakeCache.txt" >&2
  exit 2
}
candidate_build=$(binary_build_root "$candidate_binary") || {
  echo "cannot locate candidate CMakeCache.txt" >&2
  exit 2
}
baseline_source=$(cache_value "$baseline_build" CMAKE_HOME_DIRECTORY)
candidate_source=$(cache_value "$candidate_build" CMAKE_HOME_DIRECTORY)
baseline_compiler=$(cache_value "$baseline_build" CMAKE_CXX_COMPILER)
candidate_compiler=$(cache_value "$candidate_build" CMAKE_CXX_COMPILER)
baseline_profile=$(cache_value "$baseline_build" CMAKE_BUILD_TYPE)
candidate_profile=$(cache_value "$candidate_build" CMAKE_BUILD_TYPE)
if [ -z "$baseline_source" ] || [ -z "$candidate_source" ] ||
   [ "$(CDPATH= cd -- "$candidate_source" && pwd)" != "$repo_root" ] ||
   [ "$baseline_profile" != Release ] || [ "$candidate_profile" != Release ] ||
   [ "$(readlink -f "$baseline_compiler")" != \
     "$(readlink -f "$candidate_compiler")" ]; then
  echo "benchmark builds are not matched Release builds of the claimed sources" >&2
  exit 2
fi
baseline_ref=$(git -C "$baseline_source" rev-parse HEAD)
if [ "$baseline_ref" != ef25422ab2d77df340cc900c189bf10c7265fbf2 ] ||
   [ "$(git -C "$candidate_source" rev-parse HEAD)" != "$source_head" ]; then
  echo "benchmark build source refs do not match the frozen baseline/candidate" >&2
  exit 2
fi
baseline_status=$(git -C "$baseline_source" status --porcelain=v1 \
  --untracked-files=all)
baseline_changed=$(git -C "$baseline_source" diff HEAD --name-only)
baseline_cmake_policy_sha=$(git -C "$baseline_source" diff HEAD -U0 -- \
  common/CMakeLists.txt |
  sed '/^diff --git /d;/^index /d;/^--- /d;/^+++ /d;/^@@ /d' |
  sha256sum | awk '{print $1}')
if [ "$baseline_status" != " M common/CMakeLists.txt
?? common/bench/bench_runtime_wse_e5.cpp" ] ||
   [ "$baseline_changed" != "common/CMakeLists.txt" ] ||
   [ "$baseline_cmake_policy_sha" != \
     c268fe787ca7311350c42fd3ba229403261362ff418fe9506f6986581645fa0c ] ||
   ! cmp -s "$baseline_source/common/bench/bench_runtime_wse_e5.cpp" \
           "$script_dir/bench_runtime_wse_e5.cpp" ||
   ! git -C "$baseline_source" diff HEAD --check; then
  echo "baseline must contain only the reviewed E5 benchmark build overlay" >&2
  exit 2
fi
baseline_overlay_sha_initial=$(git -C "$baseline_source" diff HEAD -- \
  common/CMakeLists.txt | sha256sum | awk '{print $1}')

baseline_canonical=$baseline_build/common/ogi_common_bench_runtime_wse_e5
candidate_canonical=$candidate_build/common/ogi_common_bench_runtime_wse_e5
if [ "$(readlink -f "$baseline_canonical")" != "$baseline_binary" ] ||
   [ "$(readlink -f "$candidate_canonical")" != "$candidate_binary" ]; then
  echo "benchmark binaries must be the canonical E5 CMake targets" >&2
  exit 2
fi
echo "phase23-e5: rebuilding canonical baseline and candidate targets" >&2
cmake --build "$baseline_build" --target ogi_common_bench_runtime_wse_e5
cmake --build "$candidate_build" --target ogi_common_bench_runtime_wse_e5
if [ ! -x "$baseline_binary" ] || [ ! -x "$candidate_binary" ]; then
  echo "canonical E5 targets did not produce executable binaries" >&2
  exit 2
fi
if [ "$(cache_value "$baseline_build" CMAKE_HOME_DIRECTORY)" != \
     "$baseline_source" ] ||
   [ "$(cache_value "$candidate_build" CMAKE_HOME_DIRECTORY)" != \
     "$candidate_source" ] ||
   [ "$(cache_value "$baseline_build" CMAKE_CXX_COMPILER)" != \
     "$baseline_compiler" ] ||
   [ "$(cache_value "$candidate_build" CMAKE_CXX_COMPILER)" != \
     "$candidate_compiler" ] ||
   [ "$(cache_value "$baseline_build" CMAKE_BUILD_TYPE)" != \
     "$baseline_profile" ] ||
   [ "$(cache_value "$candidate_build" CMAKE_BUILD_TYPE)" != \
     "$candidate_profile" ]; then
  echo "CMake regenerated a different source/compiler/profile configuration" >&2
  exit 2
fi

baseline_target_dir=$baseline_build/common/CMakeFiles/ogi_common_bench_runtime_wse_e5.dir
candidate_target_dir=$candidate_build/common/CMakeFiles/ogi_common_bench_runtime_wse_e5.dir
for provenance_file in \
  "$baseline_target_dir/flags.make" "$baseline_target_dir/link.txt" \
  "$baseline_target_dir/bench/bench_runtime_wse_e5.cpp.o" \
  "$candidate_target_dir/flags.make" "$candidate_target_dir/link.txt" \
  "$candidate_target_dir/bench/bench_runtime_wse_e5.cpp.o"; do
  if [ ! -f "$provenance_file" ]; then
    echo "missing target build provenance: $provenance_file" >&2
    exit 2
  fi
done
target_value() {
  sed -n "s|^$2 = ||p" "$1/flags.make" | sed -n '1p'
}
normalized_target_includes() {
  target_value "$1" CXX_INCLUDES | awk -v source="$2" -v build="$3" '
    function replace_literal(text, needle, replacement, result, position) {
      if (needle == "") return text
      result = ""
      while ((position = index(text, needle)) != 0) {
        result = result substr(text, 1, position - 1) replacement
        text = substr(text, position + length(needle))
      }
      return result text
    }
    {
      normalized = replace_literal($0, build, "<BUILD>")
      print replace_literal(normalized, source, "<SOURCE>")
    }
  '
}
if [ "$(target_value "$baseline_target_dir" CXX_DEFINES)" != \
     "$(target_value "$candidate_target_dir" CXX_DEFINES)" ] ||
   [ "$(normalized_target_includes "$baseline_target_dir" \
        "$baseline_source" "$baseline_build")" != \
     "$(normalized_target_includes "$candidate_target_dir" \
        "$candidate_source" "$candidate_build")" ] ||
   [ "$(target_value "$baseline_target_dir" CXX_FLAGS)" != \
     "$(target_value "$candidate_target_dir" CXX_FLAGS)" ] ||
   ! cmp -s "$baseline_target_dir/link.txt" "$candidate_target_dir/link.txt"; then
  echo "benchmark target compile definitions, flags, or link options differ" >&2
  exit 2
fi
for cache_key in CMAKE_CXX_FLAGS CMAKE_CXX_FLAGS_RELEASE \
                 CMAKE_EXE_LINKER_FLAGS CMAKE_EXE_LINKER_FLAGS_RELEASE \
                 CMAKE_SYSROOT CMAKE_SYSROOT_COMPILE CMAKE_SYSROOT_LINK \
                 CMAKE_CXX_COMPILER_TARGET CMAKE_AR CMAKE_RANLIB \
                 OGI_SANITIZER OGI_SANITIZER_EFFECTIVE; do
  if [ "$(cache_value "$baseline_build" "$cache_key")" != \
       "$(cache_value "$candidate_build" "$cache_key")" ]; then
    echo "benchmark build setting differs: $cache_key" >&2
    exit 2
  fi
done
if [ "$(cache_value "$baseline_build" OGI_SANITIZER)" != none ] ||
   [ "$(cache_value "$baseline_build" OGI_SANITIZER_EFFECTIVE)" != none ]; then
  echo "qualifying E5 runs require unsanitized Release builds" >&2
  exit 2
fi
reject_sanitized_target() {
  checked_binary=$1
  checked_target=$2
  if {
       target_value "$checked_target" CXX_FLAGS
       sed -n '1p' "$checked_target/link.txt"
     } | grep -Eiq -- '-fsanitize|lib(asan|tsan|ubsan|msan)' ||
     readelf -d "$checked_binary" 2>/dev/null |
       grep -Eiq 'lib(asan|tsan|ubsan|msan)' ||
     readelf -Ws "$checked_binary" 2>/dev/null |
       grep -Eq '__asan_|__tsan_|__ubsan_|__msan_'; then
    echo "qualifying E5 target contains sanitizer instrumentation" >&2
    exit 2
  fi
}
reject_sanitized_target "$baseline_binary" "$baseline_target_dir"
reject_sanitized_target "$candidate_binary" "$candidate_target_dir"

baseline_sha_initial=$(sha256sum "$baseline_binary" | awk '{print $1}')
candidate_sha_initial=$(sha256sum "$candidate_binary" | awk '{print $1}')
baseline_source_sha_initial=$(sha256sum \
  "$baseline_source/common/bench/bench_runtime_wse_e5.cpp" | awk '{print $1}')
candidate_source_sha_initial=$(sha256sum \
  "$script_dir/bench_runtime_wse_e5.cpp" | awk '{print $1}')
baseline_cache_sha_initial=$(sha256sum "$baseline_build/CMakeCache.txt" |
  awk '{print $1}')
candidate_cache_sha_initial=$(sha256sum "$candidate_build/CMakeCache.txt" |
  awk '{print $1}')
baseline_flags_sha_initial=$(sha256sum "$baseline_target_dir/flags.make" |
  awk '{print $1}')
candidate_flags_sha_initial=$(sha256sum "$candidate_target_dir/flags.make" |
  awk '{print $1}')
baseline_link_sha_initial=$(sha256sum "$baseline_target_dir/link.txt" |
  awk '{print $1}')
candidate_link_sha_initial=$(sha256sum "$candidate_target_dir/link.txt" |
  awk '{print $1}')
baseline_object_sha_initial=$(sha256sum \
  "$baseline_target_dir/bench/bench_runtime_wse_e5.cpp.o" | awk '{print $1}')
candidate_object_sha_initial=$(sha256sum \
  "$candidate_target_dir/bench/bench_runtime_wse_e5.cpp.o" | awk '{print $1}')
baseline_cmake_sha_initial=$(sha256sum \
  "$baseline_source/common/CMakeLists.txt" | awk '{print $1}')
candidate_cmake_sha_initial=$(sha256sum \
  "$repo_root/common/CMakeLists.txt" | awk '{print $1}')
runner_sha_initial=$(sha256sum "$0" | awk '{print $1}')
analyzer_sha_initial=$(sha256sum "$analyzer" | awk '{print $1}')
compiler_path=$(readlink -f "$candidate_compiler")
compiler_sha_initial=$(sha256sum "$compiler_path" | awk '{print $1}')
compiler_sysroot=$($compiler_path -print-sysroot 2>/dev/null)
if [ -z "$compiler_sysroot" ]; then compiler_sysroot=native-default; fi
compiler_linker=$($compiler_path -print-prog-name=ld 2>/dev/null |
  sed -n '1p')
case $compiler_linker in
  */*) linker_path=$(readlink -f "$compiler_linker" 2>/dev/null || true) ;;
  *) linker_path=$(command -v "$compiler_linker" 2>/dev/null || true) ;;
esac
if [ -z "$linker_path" ] || [ ! -x "$linker_path" ]; then
  echo "configured compiler did not resolve an executable linker" >&2
  exit 2
fi
linker_sha_initial=$(sha256sum "$linker_path" | awk '{print $1}')
started_utc=$(date -u +%Y-%m-%dT%H:%M:%SZ)

case $output in
  *.tsv) output_stem=${output%.tsv} ;;
  *) output_stem=$output ;;
esac
output_directory=$(CDPATH= cd -- "$(dirname -- "$output")" && pwd -P) || {
  echo "OUTPUT directory must already exist" >&2
  exit 2
}
output=$output_directory/$(basename -- "$output")
output_stem=$output_directory/$(basename -- "$output_stem")
summary=${output_stem}-summary.tsv
manifest=${output_stem}-manifest.tsv
expected_output=$repo_root/common/bench/results/phase23-runtime-wse-e5.tsv
if [ "$output" != "$expected_output" ]; then
  echo "qualifying E5 OUTPUT must be $expected_output" >&2
  exit 2
fi
tmp_dir=$(mktemp -d "${TMPDIR:-/tmp}/libogi-runtime-wse-e5.XXXXXX")
raw_tmp=$tmp_dir/raw.tsv
summary_tmp=$tmp_dir/summary.tsv
manifest_tmp=$tmp_dir/manifest.tsv
invocation_tmp=$tmp_dir/invocation.tsv
host_tmp=$tmp_dir/host.tsv
trap 'rm -f "$raw_tmp" "$summary_tmp" "$manifest_tmp" "$invocation_tmp" "$host_tmp"; rmdir "$tmp_dir" 2>/dev/null || true' EXIT HUP INT TERM

read_host_value() {
  if [ -r "$1" ]; then
    sed -n '1p' "$1"
  else
    printf 'unavailable\n'
  fi
}

capture_host_state() {
  phase=$1
  printf 'load_average_%s\t%s\n' "$phase" \
    "$(read_host_value /proc/loadavg)" >> "$host_tmp"
  printf 'intel_no_turbo_%s\t%s\n' "$phase" \
    "$(read_host_value /sys/devices/system/cpu/intel_pstate/no_turbo)" \
    >> "$host_tmp"
  printf 'amd_boost_%s\t%s\n' "$phase" \
    "$(read_host_value /sys/devices/system/cpu/cpufreq/boost)" >> "$host_tmp"
  for observed_cpu in "$producer_cpu" "$worker_cpu"; do
    printf 'cpu_%s_governor_%s\t%s\n' "$observed_cpu" "$phase" \
      "$(read_host_value \
        "/sys/devices/system/cpu/cpu${observed_cpu}/cpufreq/scaling_governor")" \
      >> "$host_tmp"
    printf 'cpu_%s_current_frequency_khz_%s\t%s\n' \
      "$observed_cpu" "$phase" \
      "$(read_host_value \
        "/sys/devices/system/cpu/cpu${observed_cpu}/cpufreq/scaling_cur_freq")" \
      >> "$host_tmp"
  done
}
capture_host_state pre

benchmark_header='schema	family	iterations	elapsed_ns	ns_per_operation	accepted_posts	rejected_posts	executions	completion_records	checksum	expected_checksum	futex_waits	futex_timed_waits	futex_wake_ones	futex_wake_alls	allocations	deallocations	maps	unmaps	advice	residency	lock	unlock	backing_bytes	producer_cpu	worker_cpu	status'
printf 'run\tvariant\tmode\t%b\n' "$benchmark_header" > "$raw_tmp"

collect_one() {
  run=$1
  variant=$2
  mode=$3
  iterations=$4
  binary=$5
  echo "phase23-e5: run=$run variant=$variant mode=$mode" >&2
  if ! taskset -c "$producer_cpu,$worker_cpu" "$binary" "$mode" \
      "--iterations=$iterations" "--producer-cpu=$producer_cpu" \
      "--worker-cpu=$worker_cpu" > "$invocation_tmp"; then
    echo "E5 benchmark failed: run=$run variant=$variant mode=$mode" >&2
    sed -n '1,20p' "$invocation_tmp" >&2
    exit 1
  fi
  if ! awk -F '\t' -v expected_header="$(printf '%b' "$benchmark_header")" \
      -v mode="$mode" -v iterations="$iterations" \
      -v producer="$producer_cpu" -v worker="$worker_cpu" '
        NR == 1 { if ($0 != expected_header || NF != 27) bad = 1; next }
        NR == 2 {
          if (NF != 27 || $1 != 1 || $2 != mode || $3 != iterations ||
              $25 != producer || $26 != worker || $27 != 1) bad = 1
          next
        }
        NR > 2 { bad = 1 }
        END { if (NR != 2 || bad) exit 1 }
      ' "$invocation_tmp"; then
    echo "E5 benchmark emitted an invalid row" >&2
    sed -n '1,20p' "$invocation_tmp" >&2
    exit 1
  fi
  awk -F '\t' -v OFS='\t' -v run="$run" -v variant="$variant" \
      -v mode="$mode" 'NR == 2 { print run, variant, mode, $0 }' \
      "$invocation_tmp" >> "$raw_tmp"
}

run_pair() {
  run=$1
  mode=$2
  iterations=$3
  if [ $((run % 2)) -eq 1 ]; then
    collect_one "$run" baseline "$mode" "$iterations" "$baseline_binary"
    collect_one "$run" candidate "$mode" "$iterations" "$candidate_binary"
  else
    collect_one "$run" candidate "$mode" "$iterations" "$candidate_binary"
    collect_one "$run" baseline "$mode" "$iterations" "$baseline_binary"
  fi
}

collect_one 0 baseline-warmup local-chain 1000000 "$baseline_binary"
collect_one 0 candidate-warmup local-chain 1000000 "$candidate_binary"
collect_one 0 baseline-warmup park-wake 100000 "$baseline_binary"
collect_one 0 candidate-warmup park-wake 100000 "$candidate_binary"

run=1
while [ "$run" -le "$pairs" ]; do
  run_pair "$run" local-chain 1000000
  run_pair "$run" park-wake 100000
  run=$((run + 1))
done

awk -v producer_cpu="$producer_cpu" -v worker_cpu="$worker_cpu" \
    -f "$analyzer" "$raw_tmp" > "$summary_tmp"
extension_modes=$(awk -F '\t' '$11 == "extend-to-30" { seen[$2] = 1 }
  END { for (mode in seen) print mode }' "$summary_tmp")
for mode in $extension_modes; do
  case $mode in
    local-chain) iterations=1000000 ;;
    park-wake) iterations=100000 ;;
    *) echo "analyzer requested an unknown extension mode" >&2; exit 1 ;;
  esac
  run=$((pairs + 1))
  while [ "$run" -le 30 ]; do
    run_pair "$run" "$mode" "$iterations"
    run=$((run + 1))
  done
done

awk -v producer_cpu="$producer_cpu" -v worker_cpu="$worker_cpu" \
    -f "$analyzer" "$raw_tmp" > "$summary_tmp"
if awk -F '\t' 'NR > 1 && $11 != "stable" && $11 != "pass" { exit 1 }' \
    "$summary_tmp"; then
  :
else
  echo "E5 analysis rejected the candidate" >&2
  sed -n '1,80p' "$summary_tmp" >&2
  exit 1
fi
capture_host_state post
completed_utc=$(date -u +%Y-%m-%dT%H:%M:%SZ)

raw_sha=$(sha256sum "$raw_tmp" | awk '{print $1}')
summary_sha=$(sha256sum "$summary_tmp" | awk '{print $1}')
baseline_sha=$(sha256sum "$baseline_binary" | awk '{print $1}')
candidate_sha=$(sha256sum "$candidate_binary" | awk '{print $1}')
baseline_source_sha=$(sha256sum \
  "$baseline_source/common/bench/bench_runtime_wse_e5.cpp" | awk '{print $1}')
candidate_source_sha=$(sha256sum \
  "$script_dir/bench_runtime_wse_e5.cpp" | awk '{print $1}')
baseline_status_after=$(git -C "$baseline_source" status --porcelain=v1 \
  --untracked-files=all)
baseline_changed_after=$(git -C "$baseline_source" diff HEAD --name-only)
baseline_cmake_policy_sha_after=$(git -C "$baseline_source" diff HEAD -U0 -- \
  common/CMakeLists.txt |
  sed '/^diff --git /d;/^index /d;/^--- /d;/^+++ /d;/^@@ /d' |
  sha256sum | awk '{print $1}')
baseline_overlay_sha_after=$(git -C "$baseline_source" diff HEAD -- \
  common/CMakeLists.txt | sha256sum | awk '{print $1}')
if [ "$(git -C "$repo_root" rev-parse HEAD)" != "$source_head" ] ||
   [ -n "$(git -C "$repo_root" status --porcelain=v1 --untracked-files=all)" ] ||
   [ "$(git -C "$baseline_source" rev-parse HEAD)" != "$baseline_ref" ] ||
   [ "$baseline_status_after" != "$baseline_status" ] ||
   [ "$baseline_changed_after" != "$baseline_changed" ] ||
   [ "$baseline_cmake_policy_sha_after" != "$baseline_cmake_policy_sha" ] ||
   [ "$baseline_sha" != "$baseline_sha_initial" ] ||
   [ "$candidate_sha" != "$candidate_sha_initial" ] ||
   [ "$baseline_source_sha" != "$baseline_source_sha_initial" ] ||
   [ "$candidate_source_sha" != "$candidate_source_sha_initial" ] ||
   [ "$baseline_overlay_sha_after" != "$baseline_overlay_sha_initial" ]; then
  echo "benchmark sources, builds, or refs changed during E5 collection" >&2
  exit 1
fi

baseline_cache_sha=$(sha256sum "$baseline_build/CMakeCache.txt" | awk '{print $1}')
candidate_cache_sha=$(sha256sum "$candidate_build/CMakeCache.txt" | awk '{print $1}')
baseline_flags_sha=$(sha256sum "$baseline_target_dir/flags.make" | awk '{print $1}')
candidate_flags_sha=$(sha256sum "$candidate_target_dir/flags.make" | awk '{print $1}')
baseline_link_sha=$(sha256sum "$baseline_target_dir/link.txt" | awk '{print $1}')
candidate_link_sha=$(sha256sum "$candidate_target_dir/link.txt" | awk '{print $1}')
baseline_object_sha=$(sha256sum \
  "$baseline_target_dir/bench/bench_runtime_wse_e5.cpp.o" | awk '{print $1}')
candidate_object_sha=$(sha256sum \
  "$candidate_target_dir/bench/bench_runtime_wse_e5.cpp.o" | awk '{print $1}')
baseline_cmake_sha=$(sha256sum "$baseline_source/common/CMakeLists.txt" |
  awk '{print $1}')
candidate_cmake_sha=$(sha256sum "$repo_root/common/CMakeLists.txt" |
  awk '{print $1}')
runner_sha=$(sha256sum "$0" | awk '{print $1}')
analyzer_sha=$(sha256sum "$analyzer" | awk '{print $1}')
compiler_sha=$(sha256sum "$compiler_path" | awk '{print $1}')
linker_sha=$(sha256sum "$linker_path" | awk '{print $1}')
compiler_sysroot_after=$($compiler_path -print-sysroot 2>/dev/null)
if [ -z "$compiler_sysroot_after" ]; then
  compiler_sysroot_after=native-default
fi
if [ "$baseline_cache_sha" != "$baseline_cache_sha_initial" ] ||
   [ "$candidate_cache_sha" != "$candidate_cache_sha_initial" ] ||
   [ "$baseline_flags_sha" != "$baseline_flags_sha_initial" ] ||
   [ "$candidate_flags_sha" != "$candidate_flags_sha_initial" ] ||
   [ "$baseline_link_sha" != "$baseline_link_sha_initial" ] ||
   [ "$candidate_link_sha" != "$candidate_link_sha_initial" ] ||
   [ "$baseline_object_sha" != "$baseline_object_sha_initial" ] ||
   [ "$candidate_object_sha" != "$candidate_object_sha_initial" ] ||
   [ "$baseline_cmake_sha" != "$baseline_cmake_sha_initial" ] ||
   [ "$candidate_cmake_sha" != "$candidate_cmake_sha_initial" ] ||
   [ "$runner_sha" != "$runner_sha_initial" ] ||
   [ "$analyzer_sha" != "$analyzer_sha_initial" ] ||
   [ "$compiler_sha" != "$compiler_sha_initial" ] ||
   [ "$compiler_sysroot_after" != "$compiler_sysroot" ] ||
   [ "$linker_sha" != "$linker_sha_initial" ]; then
  echo "benchmark build metadata or harness changed during E5 collection" >&2
  exit 1
fi
baseline_overlay_sha=$baseline_overlay_sha_after
benchmark_sha=$candidate_source_sha

{
  printf 'schema\t1\n'
  printf 'utc\t%s\n' "$completed_utc"
  printf 'started_utc\t%s\n' "$started_utc"
  printf 'completed_utc\t%s\n' "$completed_utc"
  printf 'baseline_ref\t%s\n' "$baseline_ref"
  printf 'candidate_ref\t%s\n' "$source_head"
  printf 'candidate_clean\tyes\n'
  printf 'candidate_status_sha256\t%s\n' "$source_status_sha"
  printf 'baseline_workload_override\tnew baseline-compatible E5 benchmark and CMake target only\n'
  printf 'baseline_overlay_diff_sha256\t%s\n' "$baseline_overlay_sha"
  printf 'baseline_source\t%s\n' "$baseline_source"
  printf 'candidate_source\t%s\n' "$candidate_source"
  printf 'baseline_build\t%s\n' "$baseline_build"
  printf 'candidate_build\t%s\n' "$candidate_build"
  printf 'baseline_binary\t%s\n' "$baseline_binary"
  printf 'baseline_binary_sha256\t%s\n' "$baseline_sha"
  printf 'candidate_binary\t%s\n' "$candidate_binary"
  printf 'candidate_binary_sha256\t%s\n' "$candidate_sha"
  printf 'benchmark_source_sha256\t%s\n' "$benchmark_sha"
  printf 'baseline_benchmark_source_sha256\t%s\n' \
    "$(sha256sum "$baseline_source/common/bench/bench_runtime_wse_e5.cpp" | awk '{print $1}')"
  printf 'runner_source_sha256\t%s\n' "$runner_sha"
  printf 'analysis_source_sha256\t%s\n' "$analyzer_sha"
  printf 'raw_sha256\t%s\n' "$raw_sha"
  printf 'summary_sha256\t%s\n' "$summary_sha"
  printf 'requested_pairs\t%s\n' "$pairs"
  printf 'local_chain_pairs\t%s\n' \
    "$(awk -F '\t' '$2 == "local-chain" && $4 == "baseline" { print $5; exit }' "$summary_tmp")"
  printf 'park_wake_pairs\t%s\n' \
    "$(awk -F '\t' '$2 == "park-wake" && $4 == "baseline" { print $5; exit }' "$summary_tmp")"
  printf 'process_cpuset\t%s,%s\n' "$producer_cpu" "$worker_cpu"
  printf 'producer_cpu\t%s\n' "$producer_cpu"
  printf 'worker_cpu\t%s\n' "$worker_cpu"
  printf 'baseline_cmake_cache_sha256\t%s\n' "$baseline_cache_sha"
  printf 'candidate_cmake_cache_sha256\t%s\n' "$candidate_cache_sha"
  printf 'baseline_flags_sha256\t%s\n' "$baseline_flags_sha"
  printf 'candidate_flags_sha256\t%s\n' "$candidate_flags_sha"
  printf 'baseline_link_sha256\t%s\n' "$baseline_link_sha"
  printf 'candidate_link_sha256\t%s\n' "$candidate_link_sha"
  printf 'baseline_object_sha256\t%s\n' "$baseline_object_sha"
  printf 'candidate_object_sha256\t%s\n' "$candidate_object_sha"
  printf 'baseline_cmake_source_sha256\t%s\n' "$baseline_cmake_sha"
  printf 'candidate_cmake_source_sha256\t%s\n' "$candidate_cmake_sha"
  printf 'baseline_compile_flags\t%s\n' \
    "$(sed -n 's/^CXX_FLAGS = //p' "$baseline_target_dir/flags.make")"
  printf 'candidate_compile_flags\t%s\n' \
    "$(sed -n 's/^CXX_FLAGS = //p' "$candidate_target_dir/flags.make")"
  printf 'normalized_compile_includes\t%s\n' \
    "$(normalized_target_includes "$candidate_target_dir" \
       "$candidate_source" "$candidate_build")"
  printf 'baseline_link_command\t%s\n' \
    "$(tr '\t' ' ' < "$baseline_target_dir/link.txt" | sed -n '1p')"
  printf 'candidate_link_command\t%s\n' \
    "$(tr '\t' ' ' < "$candidate_target_dir/link.txt" | sed -n '1p')"
  printf 'compile_definitions\tOGI_FUTEX_TEST_HOOKS=1 OGI_RUNTIME_TEST_HOOKS=1 OGI_HOSTED_CXX_RUNTIME=1 _GNU_SOURCE\n'
  printf 'uname\t%s\n' "$(uname -a)"
  printf 'libc\t%s\n' "$(ldd --version 2>&1 | sed -n '1p')"
  printf 'compiler_path\t%s\n' "$compiler_path"
  printf 'compiler_sha256\t%s\n' "$compiler_sha"
  printf 'compiler\t%s\n' "$($candidate_compiler --version | sed -n '1p')"
  printf 'target_triple\t%s\n' "$($candidate_compiler -dumpmachine)"
  printf 'compiler_sysroot\t%s\n' "$compiler_sysroot"
  printf 'cmake_sysroot\t%s\n' \
    "$(manifest_value "$(cache_value "$candidate_build" CMAKE_SYSROOT)")"
  printf 'cmake_sysroot_compile\t%s\n' \
    "$(manifest_value "$(cache_value "$candidate_build" CMAKE_SYSROOT_COMPILE)")"
  printf 'cmake_sysroot_link\t%s\n' \
    "$(manifest_value "$(cache_value "$candidate_build" CMAKE_SYSROOT_LINK)")"
  printf 'linker_path\t%s\n' "$linker_path"
  printf 'linker_sha256\t%s\n' "$linker_sha"
  printf 'linker\t%s\n' "$($linker_path --version 2>/dev/null | sed -n '1p')"
  printf 'online_cpus\t%s\n' "$(sed -n '1p' /sys/devices/system/cpu/online 2>/dev/null || printf unavailable)"
  printf 'producer_core_siblings\t%s\n' "$(sed -n '1p' "/sys/devices/system/cpu/cpu${producer_cpu}/topology/core_cpus_list" 2>/dev/null || printf unavailable)"
  printf 'producer_thread_siblings\t%s\n' "$(sed -n '1p' "/sys/devices/system/cpu/cpu${producer_cpu}/topology/thread_siblings_list" 2>/dev/null || printf unavailable)"
  printf 'worker_core_siblings\t%s\n' "$(sed -n '1p' "/sys/devices/system/cpu/cpu${worker_cpu}/topology/core_cpus_list" 2>/dev/null || printf unavailable)"
  printf 'worker_thread_siblings\t%s\n' "$(sed -n '1p' "/sys/devices/system/cpu/cpu${worker_cpu}/topology/thread_siblings_list" 2>/dev/null || printf unavailable)"
  printf 'numa_online\t%s\n' "$(sed -n '1p' /sys/devices/system/node/online 2>/dev/null || printf unavailable)"
  printf 'cpu_model\t%s\n' "$(sed -n 's/^model name[[:space:]]*: //p' /proc/cpuinfo | sed -n '1p')"
  printf 'cpu_microcode\t%s\n' "$(sed -n 's/^microcode[[:space:]]*: //p' /proc/cpuinfo | sed -n '1p')"
  sed -n 'p' "$host_tmp"
} > "$manifest_tmp"

mv "$raw_tmp" "$output"
mv "$summary_tmp" "$summary"
mv "$manifest_tmp" "$manifest"
trap 'rm -f "$invocation_tmp" "$host_tmp"; rmdir "$tmp_dir" 2>/dev/null || true' EXIT HUP INT TERM
