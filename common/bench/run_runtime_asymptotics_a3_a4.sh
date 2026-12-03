#!/bin/sh
set -eu
export LC_ALL=C

if [ "$#" -lt 3 ] || [ "$#" -gt 5 ]; then
  echo "usage: $0 BASELINE_BINARY CANDIDATE_BINARY OUTPUT [PAIRS] [CPU]" >&2
  exit 2
fi

baseline_binary=$1
candidate_binary=$2
output_argument=$3
pairs=${4:-15}
cpu=${5:-0}
expected_baseline=ef25422ab2d77df340cc900c189bf10c7265fbf2
expected_baseline_tree=ed02f2fa4b93753e89c022b03d4387cac837be6c

case $pairs in
  ''|*[!0-9]*) echo "PAIRS must be an integer" >&2; exit 2 ;;
esac
if [ "$pairs" -ne 15 ]; then
  echo "A3/A4 collection starts with exactly 15 pairs and extends noisy tuples internally" >&2
  exit 2
fi
case $cpu in
  ''|*[!0-9]*) echo "CPU must be a nonnegative integer" >&2; exit 2 ;;
esac
if ! taskset -c "$cpu" true >/dev/null 2>&1; then
  echo "CPU is not available in the current process affinity" >&2
  exit 2
fi
if [ ! -x "$baseline_binary" ] || [ ! -x "$candidate_binary" ]; then
  echo "both benchmark binaries must be executable" >&2
  exit 2
fi
baseline_binary=$(readlink -f "$baseline_binary")
candidate_binary=$(readlink -f "$candidate_binary")

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd -P)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd -P)
analyzer=$script_dir/analyze_runtime_asymptotics_a3_a4.awk
benchmark_source=$script_dir/bench_runtime_asymptotics.cpp
runner_source=$script_dir/run_runtime_asymptotics_a3_a4.sh
for required in "$analyzer" "$benchmark_source" "$runner_source"; do
  if [ ! -r "$required" ]; then
    echo "missing A3/A4 benchmark harness input: $required" >&2
    exit 2
  fi
done

case $output_argument in
  *.tsv) output_stem_argument=${output_argument%.tsv} ;;
  *) output_stem_argument=$output_argument ;;
esac
output_directory=$(CDPATH= cd -- "$(dirname -- "$output_stem_argument")" &&
  pwd -P) || {
  echo "OUTPUT directory must already exist" >&2
  exit 2
}
output_stem=$output_directory/$(basename -- "$output_stem_argument")
output=${output_stem}.tsv
summary=${output_stem}-summary.tsv
manifest=${output_stem}-manifest.tsv
expected_output=$repo_root/common/bench/results/phase23-runtime-asymptotics-a3-a4.tsv
if [ "$output" != "$expected_output" ]; then
  echo "qualifying A3/A4 OUTPUT must be $expected_output" >&2
  exit 2
fi
for artifact in "$output" "$summary" "$manifest"; do
  if [ -e "$artifact" ] || [ -L "$artifact" ]; then
    echo "refusing to overwrite an existing A3/A4 artifact: $artifact" >&2
    exit 2
  fi
  if [ "$artifact" = "$baseline_binary" ] ||
     [ "$artifact" = "$candidate_binary" ] || [ "$artifact" = "$analyzer" ] ||
     [ "$artifact" = "$benchmark_source" ] ||
     [ "$artifact" = "$runner_source" ]; then
    echo "OUTPUT artifacts must not overwrite benchmark or harness inputs" >&2
    exit 2
  fi
done

binary_build_root() {
  search_dir=$(CDPATH= cd -- "$(dirname -- "$1")" && pwd -P)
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
  if [ -n "$1" ]; then printf '%s' "$1"; else printf unavailable; fi
}

baseline_build=$(binary_build_root "$baseline_binary") || {
  echo "cannot locate baseline CMakeCache.txt" >&2
  exit 2
}
candidate_build=$(binary_build_root "$candidate_binary") || {
  echo "cannot locate candidate CMakeCache.txt" >&2
  exit 2
}
baseline_source_raw=$(cache_value "$baseline_build" CMAKE_HOME_DIRECTORY)
candidate_source_raw=$(cache_value "$candidate_build" CMAKE_HOME_DIRECTORY)
baseline_source=$(CDPATH= cd -- "$baseline_source_raw" && pwd -P) || {
  echo "baseline CMake source directory is unavailable" >&2
  exit 2
}
candidate_source=$(CDPATH= cd -- "$candidate_source_raw" && pwd -P) || {
  echo "candidate CMake source directory is unavailable" >&2
  exit 2
}
if [ "$baseline_source" = "$candidate_source" ] ||
   [ "$candidate_source" != "$repo_root" ]; then
  echo "baseline and candidate must be distinct worktrees and candidate must be this repository" >&2
  exit 2
fi

baseline_head=$(git -C "$baseline_source" rev-parse HEAD)
baseline_tree=$(git -C "$baseline_source" rev-parse 'HEAD^{tree}')
candidate_head=$(git -C "$repo_root" rev-parse HEAD)
candidate_tree=$(git -C "$repo_root" rev-parse 'HEAD^{tree}')
baseline_status=$(git -C "$baseline_source" status --porcelain=v1 \
  --untracked-files=all)
candidate_status=$(git -C "$repo_root" status --porcelain=v1 \
  --untracked-files=all)
if [ "$baseline_head" != "$expected_baseline" ] ||
   [ "$baseline_tree" != "$expected_baseline_tree" ]; then
  echo "baseline worktree must be exact ef25422" >&2
  exit 2
fi
if [ -n "$baseline_status" ] || [ -n "$candidate_status" ]; then
  echo "qualifying A3/A4 runs require clean baseline and candidate worktrees" >&2
  exit 2
fi
baseline_status_sha=$(printf '%s' "$baseline_status" | sha256sum |
  awk '{print $1}')
candidate_status_sha=$(printf '%s' "$candidate_status" | sha256sum |
  awk '{print $1}')

for source_path in common/bench/bench_runtime_asymptotics.cpp \
                   common/bench/analyze_runtime_asymptotics_a3_a4.awk \
                   common/bench/run_runtime_asymptotics_a3_a4.sh; do
  working_blob=$(git -C "$repo_root" hash-object "$repo_root/$source_path")
  head_blob=$(git -C "$repo_root" rev-parse "$candidate_head:$source_path")
  if [ "$working_blob" != "$head_blob" ]; then
    echo "A3/A4 gate source does not match candidate HEAD: $source_path" >&2
    exit 2
  fi
done
baseline_benchmark_blob=$(git -C "$baseline_source" rev-parse \
  "$baseline_head:common/bench/bench_runtime_asymptotics.cpp")
candidate_benchmark_blob=$(git -C "$repo_root" rev-parse \
  "$candidate_head:common/bench/bench_runtime_asymptotics.cpp")
if [ "$baseline_benchmark_blob" != "$candidate_benchmark_blob" ] ||
   ! cmp -s "$baseline_source/common/bench/bench_runtime_asymptotics.cpp" \
           "$benchmark_source"; then
  echo "A3/A4 rerun requires the byte-identical frozen Phase 20 benchmark" >&2
  exit 2
fi

baseline_canonical=$baseline_build/common/ogi_common_bench_runtime_asymptotics
candidate_canonical=$candidate_build/common/ogi_common_bench_runtime_asymptotics
if [ "$(readlink -f "$baseline_canonical")" != "$baseline_binary" ] ||
   [ "$(readlink -f "$candidate_canonical")" != "$candidate_binary" ]; then
  echo "benchmark binaries must be canonical runtime-asymptotics CMake targets" >&2
  exit 2
fi

baseline_compiler=$(cache_value "$baseline_build" CMAKE_CXX_COMPILER)
candidate_compiler=$(cache_value "$candidate_build" CMAKE_CXX_COMPILER)
baseline_profile=$(cache_value "$baseline_build" CMAKE_BUILD_TYPE)
candidate_profile=$(cache_value "$candidate_build" CMAKE_BUILD_TYPE)
baseline_generator=$(cache_value "$baseline_build" CMAKE_GENERATOR)
candidate_generator=$(cache_value "$candidate_build" CMAKE_GENERATOR)
if [ "$baseline_profile" != Release ] || [ "$candidate_profile" != Release ] ||
   [ "$baseline_generator" != "Unix Makefiles" ] ||
   [ "$candidate_generator" != "$baseline_generator" ] ||
   [ "$(readlink -f "$baseline_compiler")" != \
     "$(readlink -f "$candidate_compiler")" ]; then
  echo "benchmark builds must use matched Release Unix Makefiles and compiler" >&2
  exit 2
fi
for cache_key in CMAKE_CXX_FLAGS CMAKE_CXX_FLAGS_RELEASE \
                 CMAKE_EXE_LINKER_FLAGS CMAKE_EXE_LINKER_FLAGS_RELEASE \
                 CMAKE_SYSROOT CMAKE_SYSROOT_COMPILE CMAKE_SYSROOT_LINK \
                 CMAKE_CXX_COMPILER_TARGET CMAKE_AR CMAKE_RANLIB \
                 BUILD_TESTING OGI_STRICT_RUNTIME OGI_SANITIZER \
                 OGI_SANITIZER_EFFECTIVE OGI_ENABLE_STDLIB_BASELINES; do
  if [ "$(cache_value "$baseline_build" "$cache_key")" != \
       "$(cache_value "$candidate_build" "$cache_key")" ]; then
    echo "benchmark build setting differs: $cache_key" >&2
    exit 2
  fi
done
if [ "$(cache_value "$baseline_build" BUILD_TESTING)" != ON ] ||
   [ "$(cache_value "$baseline_build" OGI_STRICT_RUNTIME)" != OFF ] ||
   [ "$(cache_value "$baseline_build" OGI_SANITIZER)" != none ] ||
   [ "$(cache_value "$baseline_build" OGI_SANITIZER_EFFECTIVE)" != none ]; then
  echo "A3/A4 collection requires testing-enabled, non-strict, unsanitized Release builds" >&2
  exit 2
fi

echo "phase23-asymptotics: rebuilding canonical baseline and candidate targets" >&2
cmake --build "$baseline_build" --target ogi_common_bench_runtime_asymptotics
cmake --build "$candidate_build" --target ogi_common_bench_runtime_asymptotics
if [ ! -x "$baseline_binary" ] || [ ! -x "$candidate_binary" ]; then
  echo "canonical runtime-asymptotics targets did not produce executables" >&2
  exit 2
fi
if [ "$(CDPATH= cd -- "$(cache_value "$baseline_build" CMAKE_HOME_DIRECTORY)" && pwd -P)" != "$baseline_source" ] ||
   [ "$(CDPATH= cd -- "$(cache_value "$candidate_build" CMAKE_HOME_DIRECTORY)" && pwd -P)" != "$candidate_source" ] ||
   [ "$(cache_value "$baseline_build" CMAKE_CXX_COMPILER)" != \
     "$baseline_compiler" ] ||
   [ "$(cache_value "$candidate_build" CMAKE_CXX_COMPILER)" != \
     "$candidate_compiler" ] ||
   [ "$(cache_value "$baseline_build" CMAKE_BUILD_TYPE)" != Release ] ||
   [ "$(cache_value "$candidate_build" CMAKE_BUILD_TYPE)" != Release ]; then
  echo "CMake regenerated a different source/compiler/profile configuration" >&2
  exit 2
fi

baseline_target_dir=$baseline_build/common/CMakeFiles/ogi_common_bench_runtime_asymptotics.dir
candidate_target_dir=$candidate_build/common/CMakeFiles/ogi_common_bench_runtime_asymptotics.dir
for provenance_file in \
  "$baseline_target_dir/flags.make" "$baseline_target_dir/link.txt" \
  "$baseline_target_dir/bench/bench_runtime_asymptotics.cpp.o" \
  "$baseline_build/generated/include/ogi/config.hpp" \
  "$candidate_target_dir/flags.make" "$candidate_target_dir/link.txt" \
  "$candidate_target_dir/bench/bench_runtime_asymptotics.cpp.o" \
  "$candidate_build/generated/include/ogi/config.hpp"; do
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
   ! cmp -s "$baseline_target_dir/link.txt" "$candidate_target_dir/link.txt" ||
   ! cmp -s "$baseline_build/generated/include/ogi/config.hpp" \
           "$candidate_build/generated/include/ogi/config.hpp"; then
  echo "runtime-asymptotics target definitions, includes, flags, link options, or generated config differ" >&2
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
    echo "qualifying runtime-asymptotics target contains sanitizer instrumentation" >&2
    exit 2
  fi
}
reject_sanitized_target "$baseline_binary" "$baseline_target_dir"
reject_sanitized_target "$candidate_binary" "$candidate_target_dir"

compiler=$(readlink -f "$candidate_compiler")
compiler_linker=$("$compiler" -print-prog-name=ld 2>/dev/null | sed -n '1p')
case $compiler_linker in
  */*) linker=$(readlink -f "$compiler_linker" 2>/dev/null || true) ;;
  *) linker=$(command -v "$compiler_linker" 2>/dev/null || true) ;;
esac
if [ -z "$linker" ] || [ ! -x "$linker" ]; then
  echo "configured compiler did not resolve an executable linker" >&2
  exit 2
fi
compiler_sysroot=$("$compiler" -print-sysroot 2>/dev/null || true)
if [ -z "$compiler_sysroot" ]; then compiler_sysroot=native-default; fi

baseline_binary_sha=$(sha256sum "$baseline_binary" | awk '{print $1}')
candidate_binary_sha=$(sha256sum "$candidate_binary" | awk '{print $1}')
baseline_benchmark_sha=$(sha256sum \
  "$baseline_source/common/bench/bench_runtime_asymptotics.cpp" | awk '{print $1}')
candidate_benchmark_sha=$(sha256sum "$benchmark_source" | awk '{print $1}')
baseline_cache_sha=$(sha256sum "$baseline_build/CMakeCache.txt" | awk '{print $1}')
candidate_cache_sha=$(sha256sum "$candidate_build/CMakeCache.txt" | awk '{print $1}')
baseline_flags_sha=$(sha256sum "$baseline_target_dir/flags.make" | awk '{print $1}')
candidate_flags_sha=$(sha256sum "$candidate_target_dir/flags.make" | awk '{print $1}')
baseline_link_sha=$(sha256sum "$baseline_target_dir/link.txt" | awk '{print $1}')
candidate_link_sha=$(sha256sum "$candidate_target_dir/link.txt" | awk '{print $1}')
baseline_object_sha=$(sha256sum \
  "$baseline_target_dir/bench/bench_runtime_asymptotics.cpp.o" | awk '{print $1}')
candidate_object_sha=$(sha256sum \
  "$candidate_target_dir/bench/bench_runtime_asymptotics.cpp.o" | awk '{print $1}')
baseline_config_sha=$(sha256sum \
  "$baseline_build/generated/include/ogi/config.hpp" | awk '{print $1}')
candidate_config_sha=$(sha256sum \
  "$candidate_build/generated/include/ogi/config.hpp" | awk '{print $1}')
baseline_cmake_sha=$(sha256sum "$baseline_source/common/CMakeLists.txt" |
  awk '{print $1}')
candidate_cmake_sha=$(sha256sum "$repo_root/common/CMakeLists.txt" |
  awk '{print $1}')
runner_sha=$(sha256sum "$runner_source" | awk '{print $1}')
analyzer_sha=$(sha256sum "$analyzer" | awk '{print $1}')
compiler_sha=$(sha256sum "$compiler" | awk '{print $1}')
linker_sha=$(sha256sum "$linker" | awk '{print $1}')

baseline_common_tree=$(git -C "$baseline_source" rev-parse \
  "$baseline_head:common/include")
candidate_common_tree=$(git -C "$repo_root" rev-parse \
  "$candidate_head:common/include")
baseline_memory_blob=$(git -C "$baseline_source" rev-parse \
  "$baseline_head:common/include/ogi/memory.hpp")
candidate_memory_blob=$(git -C "$repo_root" rev-parse \
  "$candidate_head:common/include/ogi/memory.hpp")
baseline_chain_blob=$(git -C "$baseline_source" rev-parse \
  "$baseline_head:common/include/ogi/chain.hpp")
candidate_chain_blob=$(git -C "$repo_root" rev-parse \
  "$candidate_head:common/include/ogi/chain.hpp")

# Stage beside the repository, outside its worktree, so the final renames stay
# on the result filesystem without making the candidate appear dirty.
tmp_parent=$(dirname -- "$repo_root")
tmp_dir=$(mktemp -d "$tmp_parent/.libogi-runtime-asymptotics-a3-a4.XXXXXX")
if [ "$(stat -c %d "$tmp_dir")" != "$(stat -c %d "$output_directory")" ]; then
  echo "A3/A4 staging and result directories must share a filesystem" >&2
  rmdir "$tmp_dir"
  exit 2
fi
raw_tmp=$tmp_dir/raw.tsv
summary_tmp=$tmp_dir/summary.tsv
manifest_tmp=$tmp_dir/manifest.tsv
invocation_tmp=$tmp_dir/invocation.tsv
host_tmp=$tmp_dir/host.tsv
trap 'rm -f "$raw_tmp" "$summary_tmp" "$manifest_tmp" \
  "$invocation_tmp" "$host_tmp"; rmdir "$tmp_dir" 2>/dev/null || true' \
  EXIT HUP INT TERM

read_host_value() {
  if [ -r "$1" ]; then sed -n '1p' "$1"; else printf 'unavailable\n'; fi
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
  printf 'cpu_%s_governor_%s\t%s\n' "$cpu" "$phase" \
    "$(read_host_value \
      "/sys/devices/system/cpu/cpu${cpu}/cpufreq/scaling_governor")" \
    >> "$host_tmp"
  printf 'cpu_%s_current_frequency_khz_%s\t%s\n' "$cpu" "$phase" \
    "$(read_host_value \
      "/sys/devices/system/cpu/cpu${cpu}/cpufreq/scaling_cur_freq")" \
    >> "$host_tmp"
}

capture_host_state pre
started_utc=$(date -u +%Y-%m-%dT%H:%M:%SZ)
benchmark_header='schema\tfamily\tinput_count\toperations\telapsed_ns\tns_per_operation\tfinal_size\tpieces\tblocks\tallocations\tdeallocations\tdeallocated_bytes\ttail_walk_steps\talias_piece_scans\tdestructions\tpage_start_zones\tpage_words_scanned\thash_calls\tprobe_steps\tcapacity_before\tcapacity_after\tchecksum'
printf 'run\tvariant\tmode\t%b\n' "$benchmark_header" > "$raw_tmp"

collect_one() {
  run=$1
  variant=$2
  mode=$3
  count=$4
  binary=$5
  case $mode in
    chain-erase) expected_family=chain_erase_range ;;
    page-distribution) expected_family=page_multi_distribution ;;
    *) echo "internal error: unknown A3/A4 mode" >&2; exit 1 ;;
  esac
  echo "phase23-asymptotics: run=$run variant=$variant mode=$mode count=$count" >&2
  if ! taskset -c "$cpu" "$binary" "$mode" "--count=$count" \
      > "$invocation_tmp"; then
    echo "A3/A4 benchmark failed: run=$run variant=$variant mode=$mode count=$count" >&2
    sed -n '1,20p' "$invocation_tmp" >&2
    exit 1
  fi
  if ! awk -F '\t' -v expected_header="$(printf '%b' "$benchmark_header")" \
      -v family="$expected_family" -v count="$count" '
        NR == 1 { if ($0 != expected_header || NF != 22) bad = 1; next }
        NR == 2 {
          if (NF != 22 || $1 != 1 || $2 != family || $3 != count ||
              $4 != count) bad = 1
          next
        }
        NR > 2 { bad = 1 }
        END { if (NR != 2 || bad) exit 1 }
      ' "$invocation_tmp"; then
    echo "A3/A4 benchmark emitted an invalid row" >&2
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
  count=$3
  if [ $((run % 2)) -eq 1 ]; then
    collect_one "$run" baseline "$mode" "$count" "$baseline_binary"
    collect_one "$run" candidate "$mode" "$count" "$candidate_binary"
  else
    collect_one "$run" candidate "$mode" "$count" "$candidate_binary"
    collect_one "$run" baseline "$mode" "$count" "$baseline_binary"
  fi
}

collect_tuple() {
  mode=$1
  count=$2
  collect_one 0 baseline-warmup "$mode" "$count" "$baseline_binary"
  collect_one 0 candidate-warmup "$mode" "$count" "$candidate_binary"
  run=1
  while [ "$run" -le "$pairs" ]; do
    run_pair "$run" "$mode" "$count"
    run=$((run + 1))
  done
}

for count in 4096 8192 16384 32768 65536; do
  collect_tuple chain-erase "$count"
done
for count in 2 4 8 16 32; do
  collect_tuple page-distribution "$count"
done

if ! awk -f "$analyzer" "$raw_tmp" > "$summary_tmp"; then
  echo "initial A3/A4 structural analysis failed" >&2
  exit 1
fi
extension_keys=$(awk -F '\t' '$5 == "candidate-over-baseline" &&
    $12 == "extend-to-30" { print $2 ":" $3 }' "$summary_tmp")
for key in $extension_keys; do
  mode=${key%:*}
  count=${key#*:}
  case $mode:$count in
    chain-erase:4096|chain-erase:8192|chain-erase:16384|\
    chain-erase:32768|chain-erase:65536|page-distribution:2|\
    page-distribution:4|page-distribution:8|page-distribution:16|\
    page-distribution:32) ;;
    *) echo "analyzer requested an unknown A3/A4 extension tuple" >&2; exit 1 ;;
  esac
  run=$((pairs + 1))
  while [ "$run" -le 30 ]; do
    run_pair "$run" "$mode" "$count"
    run=$((run + 1))
  done
done

if ! awk -f "$analyzer" "$raw_tmp" > "$summary_tmp"; then
  echo "final A3/A4 structural analysis failed" >&2
  exit 1
fi
if awk -F '\t' 'NR > 1 && $12 != "stable" && $12 != "pass" &&
    $12 != "informational-noisy" { exit 1 }' "$summary_tmp"; then
  :
else
  echo "runtime-asymptotics A3/A4 analysis rejected the candidate" >&2
  sed -n '1,100p' "$summary_tmp" >&2
  exit 1
fi

capture_host_state post
completed_utc=$(date -u +%Y-%m-%dT%H:%M:%SZ)

if [ "$(git -C "$baseline_source" rev-parse HEAD)" != "$baseline_head" ] ||
   [ "$(git -C "$baseline_source" rev-parse 'HEAD^{tree}')" != \
     "$baseline_tree" ] ||
   [ -n "$(git -C "$baseline_source" status --porcelain=v1 --untracked-files=all)" ] ||
   [ "$(git -C "$repo_root" rev-parse HEAD)" != "$candidate_head" ] ||
   [ "$(git -C "$repo_root" rev-parse 'HEAD^{tree}')" != "$candidate_tree" ] ||
   [ -n "$(git -C "$repo_root" status --porcelain=v1 --untracked-files=all)" ]; then
  echo "source ref, tree, or clean status changed during A3/A4 collection" >&2
  exit 1
fi

check_hash() {
  observed=$(sha256sum "$1" | awk '{print $1}')
  if [ "$observed" != "$2" ]; then
    echo "A3/A4 provenance input changed during collection: $1" >&2
    exit 1
  fi
}
check_hash "$baseline_binary" "$baseline_binary_sha"
check_hash "$candidate_binary" "$candidate_binary_sha"
check_hash "$baseline_source/common/bench/bench_runtime_asymptotics.cpp" \
  "$baseline_benchmark_sha"
check_hash "$benchmark_source" "$candidate_benchmark_sha"
check_hash "$baseline_build/CMakeCache.txt" "$baseline_cache_sha"
check_hash "$candidate_build/CMakeCache.txt" "$candidate_cache_sha"
check_hash "$baseline_target_dir/flags.make" "$baseline_flags_sha"
check_hash "$candidate_target_dir/flags.make" "$candidate_flags_sha"
check_hash "$baseline_target_dir/link.txt" "$baseline_link_sha"
check_hash "$candidate_target_dir/link.txt" "$candidate_link_sha"
check_hash "$baseline_target_dir/bench/bench_runtime_asymptotics.cpp.o" \
  "$baseline_object_sha"
check_hash "$candidate_target_dir/bench/bench_runtime_asymptotics.cpp.o" \
  "$candidate_object_sha"
check_hash "$baseline_build/generated/include/ogi/config.hpp" \
  "$baseline_config_sha"
check_hash "$candidate_build/generated/include/ogi/config.hpp" \
  "$candidate_config_sha"
check_hash "$baseline_source/common/CMakeLists.txt" "$baseline_cmake_sha"
check_hash "$repo_root/common/CMakeLists.txt" "$candidate_cmake_sha"
check_hash "$runner_source" "$runner_sha"
check_hash "$analyzer" "$analyzer_sha"
check_hash "$compiler" "$compiler_sha"
check_hash "$linker" "$linker_sha"
compiler_sysroot_after=$("$compiler" -print-sysroot 2>/dev/null || true)
if [ -z "$compiler_sysroot_after" ]; then compiler_sysroot_after=native-default; fi
if [ "$compiler_sysroot_after" != "$compiler_sysroot" ]; then
  echo "compiler sysroot changed during A3/A4 collection" >&2
  exit 1
fi
for artifact in "$output" "$summary" "$manifest"; do
  if [ -e "$artifact" ] || [ -L "$artifact" ]; then
    echo "A3/A4 output appeared during collection: $artifact" >&2
    exit 1
  fi
done

raw_sha=$(sha256sum "$raw_tmp" | awk '{print $1}')
summary_sha=$(sha256sum "$summary_tmp" | awk '{print $1}')
{
  printf 'schema\t1\n'
  printf 'scope\tPhase 23 affected A3 chain-erase and A4 page-distribution frozen series\n'
  printf 'started_utc\t%s\n' "$started_utc"
  printf 'completed_utc\t%s\n' "$completed_utc"
  printf 'baseline_ref\t%s\n' "$baseline_head"
  printf 'baseline_tree\t%s\n' "$baseline_tree"
  printf 'baseline_clean\tyes\n'
  printf 'baseline_status_sha256\t%s\n' "$baseline_status_sha"
  printf 'baseline_overlay\tnone\n'
  printf 'candidate_ref\t%s\n' "$candidate_head"
  printf 'candidate_tree\t%s\n' "$candidate_tree"
  printf 'candidate_clean\tyes\n'
  printf 'candidate_status_sha256\t%s\n' "$candidate_status_sha"
  printf 'baseline_source\t%s\n' "$baseline_source"
  printf 'candidate_source\t%s\n' "$repo_root"
  printf 'baseline_build\t%s\n' "$baseline_build"
  printf 'candidate_build\t%s\n' "$candidate_build"
  printf 'baseline_binary\t%s\n' "$baseline_binary"
  printf 'baseline_binary_sha256\t%s\n' "$baseline_binary_sha"
  printf 'candidate_binary\t%s\n' "$candidate_binary"
  printf 'candidate_binary_sha256\t%s\n' "$candidate_binary_sha"
  printf 'benchmark_blob\t%s\n' "$candidate_benchmark_blob"
  printf 'baseline_benchmark_source_sha256\t%s\n' "$baseline_benchmark_sha"
  printf 'candidate_benchmark_source_sha256\t%s\n' "$candidate_benchmark_sha"
  printf 'baseline_common_include_tree\t%s\n' "$baseline_common_tree"
  printf 'candidate_common_include_tree\t%s\n' "$candidate_common_tree"
  printf 'baseline_memory_blob\t%s\n' "$baseline_memory_blob"
  printf 'candidate_memory_blob\t%s\n' "$candidate_memory_blob"
  printf 'baseline_chain_blob\t%s\n' "$baseline_chain_blob"
  printf 'candidate_chain_blob\t%s\n' "$candidate_chain_blob"
  printf 'runner_source_sha256\t%s\n' "$runner_sha"
  printf 'analysis_source_sha256\t%s\n' "$analyzer_sha"
  printf 'raw_sha256\t%s\n' "$raw_sha"
  printf 'summary_sha256\t%s\n' "$summary_sha"
  printf 'requested_pairs\t%s\n' "$pairs"
  printf 'sample_counts\t%s\n' \
    "$(awk -F '\t' '$5 == "baseline" { printf "%s/%s=%s;", $2, $3, $6 }' \
       "$summary_tmp")"
  printf 'a3_scales\t4096,8192,16384,32768,65536\n'
  printf 'a4_scales\t2,4,8,16,32\n'
  printf 'a5_disposition\tnot rerun; hash algorithms are byte-identical and their page backing allocation/deallocation remains outside the timed intervals\n'
  printf 'process_cpuset\t%s\n' "$cpu"
  printf 'pair_order\todd AB, even BA; one independent process per sample\n'
  printf 'decision_policy\t15 pairs; extend a tuple to 30 when either side MAD/median exceeds 3%%; stable candidate median <= 1.05 * baseline; still-noisy timing informational; exact rows always authoritative\n'
  printf 'baseline_cmake_cache_sha256\t%s\n' "$baseline_cache_sha"
  printf 'candidate_cmake_cache_sha256\t%s\n' "$candidate_cache_sha"
  printf 'baseline_flags_sha256\t%s\n' "$baseline_flags_sha"
  printf 'candidate_flags_sha256\t%s\n' "$candidate_flags_sha"
  printf 'baseline_link_sha256\t%s\n' "$baseline_link_sha"
  printf 'candidate_link_sha256\t%s\n' "$candidate_link_sha"
  printf 'baseline_object_sha256\t%s\n' "$baseline_object_sha"
  printf 'candidate_object_sha256\t%s\n' "$candidate_object_sha"
  printf 'baseline_generated_config_sha256\t%s\n' "$baseline_config_sha"
  printf 'candidate_generated_config_sha256\t%s\n' "$candidate_config_sha"
  printf 'baseline_cmake_source_sha256\t%s\n' "$baseline_cmake_sha"
  printf 'candidate_cmake_source_sha256\t%s\n' "$candidate_cmake_sha"
  printf 'compile_definitions\t%s\n' \
    "$(target_value "$candidate_target_dir" CXX_DEFINES)"
  printf 'compile_flags\t%s\n' \
    "$(target_value "$candidate_target_dir" CXX_FLAGS)"
  printf 'normalized_compile_includes\t%s\n' \
    "$(normalized_target_includes "$candidate_target_dir" \
       "$candidate_source" "$candidate_build")"
  printf 'baseline_link_command\t%s\n' \
    "$(tr '\t' ' ' < "$baseline_target_dir/link.txt" | sed -n '1p')"
  printf 'candidate_link_command\t%s\n' \
    "$(tr '\t' ' ' < "$candidate_target_dir/link.txt" | sed -n '1p')"
  printf 'compiler_path\t%s\n' "$compiler"
  printf 'compiler_sha256\t%s\n' "$compiler_sha"
  printf 'compiler_version\t%s\n' "$("$compiler" --version | sed -n '1p')"
  printf 'target_triple\t%s\n' "$("$compiler" -dumpmachine)"
  printf 'compiler_sysroot\t%s\n' "$compiler_sysroot"
  printf 'cmake_sysroot\t%s\n' \
    "$(manifest_value "$(cache_value "$candidate_build" CMAKE_SYSROOT)")"
  printf 'cmake_sysroot_compile\t%s\n' \
    "$(manifest_value "$(cache_value "$candidate_build" CMAKE_SYSROOT_COMPILE)")"
  printf 'cmake_sysroot_link\t%s\n' \
    "$(manifest_value "$(cache_value "$candidate_build" CMAKE_SYSROOT_LINK)")"
  printf 'linker_path\t%s\n' "$linker"
  printf 'linker_sha256\t%s\n' "$linker_sha"
  printf 'linker_version\t%s\n' "$("$linker" --version 2>/dev/null | sed -n '1p')"
  printf 'uname\t%s\n' "$(uname -a)"
  printf 'libc\t%s\n' "$(ldd --version 2>&1 | sed -n '1p')"
  printf 'online_cpus\t%s\n' \
    "$(read_host_value /sys/devices/system/cpu/online)"
  printf 'cpu_core_siblings\t%s\n' \
    "$(read_host_value "/sys/devices/system/cpu/cpu${cpu}/topology/core_cpus_list")"
  printf 'cpu_thread_siblings\t%s\n' \
    "$(read_host_value "/sys/devices/system/cpu/cpu${cpu}/topology/thread_siblings_list")"
  printf 'numa_online\t%s\n' \
    "$(read_host_value /sys/devices/system/node/online)"
  printf 'cpu_model\t%s\n' \
    "$(sed -n 's/^model name[[:space:]]*: //p' /proc/cpuinfo | sed -n '1p')"
  printf 'cpu_microcode\t%s\n' \
    "$(sed -n 's/^microcode[[:space:]]*: //p' /proc/cpuinfo | sed -n '1p')"
  printf 'end_recheck\trefs,trees,clean statuses,binaries,benchmark,CMake caches,target flags,links,objects,harness,compiler,linker,and sysroot unchanged\n'
  sed -n 'p' "$host_tmp"
} > "$manifest_tmp"

# The manifest is renamed last and acts as the completion marker. No artifact
# is published until collection, structural validation, policy analysis, and
# every provenance recheck have passed.
mv "$summary_tmp" "$summary"
mv "$raw_tmp" "$output"
mv "$manifest_tmp" "$manifest"
