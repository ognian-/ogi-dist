#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
analyzer=$script_dir/analyze_cdra_composite.sh
arena_bytes=4294967296

if [ "$#" -ne 4 ]; then
  echo "usage: $0 BENCHMARK_BINARY OUTPUT_STEM ITERATIONS LEAF_BYTES" >&2
  exit 2
fi

binary=$1
output_stem=$2
iterations=$3
leaf_bytes=$4

case "$iterations" in
  *[!0-9]*|'') echo "ITERATIONS must be a positive integer" >&2; exit 2 ;;
  0) echo "ITERATIONS must be non-zero" >&2; exit 2 ;;
esac
case "$leaf_bytes" in
  4096|16384) ;;
  *) echo "LEAF_BYTES must be 4096 or 16384" >&2; exit 2 ;;
esac

if [ ! -x "$binary" ]; then
  echo "benchmark binary is not executable: $binary" >&2
  exit 2
fi
reported_leaf_bytes=$("$binary" --leaf-bytes) || {
  echo "benchmark did not report its leaf geometry" >&2
  exit 2
}
if [ "$reported_leaf_bytes" != "$leaf_bytes" ]; then
  echo "LEAF_BYTES=$leaf_bytes does not match binary geometry $reported_leaf_bytes" >&2
  exit 2
fi
if [ ! -x "$analyzer" ]; then
  echo "benchmark analyzer is not executable: $analyzer" >&2
  exit 2
fi
if ! command -v taskset >/dev/null 2>&1; then
  echo "taskset is required for pinned CDRA measurements" >&2
  exit 2
fi

raw=${output_stem}-raw.tsv
summary=${output_stem}-summary.tsv
comparisons=${output_stem}-comparisons.tsv
assessment=${output_stem}-assessment.tsv
manifest=${output_stem}-manifest.tsv
output_dir=$(dirname -- "$output_stem")
mkdir -p "$output_dir"

temporary_dir=$(mktemp -d "${TMPDIR:-/tmp}/ogi-cdra-composite.XXXXXX")
trap 'rm -r -- "$temporary_dir"' EXIT HUP INT TERM
raw_temporary=$temporary_dir/raw.tsv
summary_temporary=$temporary_dir/summary.tsv
comparisons_temporary=$temporary_dir/comparisons.tsv
assessment_temporary=$temporary_dir/assessment.tsv

allowed=$(sed -n 's/^Cpus_allowed_list:[[:space:]]*//p' /proc/self/status)
cpu=$(printf '%s\n' "$allowed" | sed 's/[-,].*$//')
case "$cpu" in
  *[!0-9]*|'') echo "cannot select a CPU from Cpus_allowed_list=$allowed" >&2; exit 2 ;;
esac

benchmark_header='schema\tworkload\tvariant\toperations\telapsed_ns\trequested_bytes\tallocator_requested_bytes\treturned_bytes\tcommitted_bytes\tlive_bytes\tpeak_owned_bytes\tpeak_committed_bytes\tcopied_bytes\tcopy_move_constructors\tsaved_pointer_failures\tmetadata_bytes\tbookkeeping_bytes\tdirectory_used_entries\tdirectory_capacity\tdirectory_entry_bytes\tdirectory_used_bytes\tdirectory_provisioned_bytes\tsegments_returned\tsegment_visits\tlargest_free_bytes\tlate_large_success\tvisited_units\tsplits\tcoalesces\texpansion_attempts\texpansion_successes\tallocation_calls\tfull_recovery\tchecksum'
printf 'pair\tposition\tsample\t%b\n' "$benchmark_header" > "$raw_temporary"

variants='page_direct page_control chain_allocator cdra_pack cdra_declared composite4 composite32'
reverse_variants='composite32 composite4 cdra_declared cdra_pack chain_allocator page_control page_direct'
workloads='raw_order chain_trace segmented_append planned_segmented_append awkward_capacity segment_walk'
reverse_workloads='segment_walk awkward_capacity planned_segmented_append segmented_append chain_trace raw_order'

run_binary() {
  run_variant=$1
  run_workload=$2
  output=$(LC_ALL=C taskset -c "$cpu" "$binary" "$run_variant" \
    "$run_workload" "$iterations") || {
    echo "CDRA benchmark failed: variant=$run_variant workload=$run_workload" >&2
    exit 1
  }
  header=$(printf '%s\n' "$output" | sed -n '1p')
  row=$(printf '%s\n' "$output" | sed -n '2p')
  expected_header=$(printf '%b' "$benchmark_header")
  if [ "$header" != "$expected_header" ] || [ -z "$row" ] ||
     [ "$(printf '%s\n' "$output" | wc -l | tr -d ' ')" -ne 2 ]; then
    echo "invalid CDRA benchmark output: variant=$run_variant workload=$run_workload" >&2
    exit 1
  fi
}

run_matrix() {
  pair=$1
  position=$2
  matrix_workloads=$3
  matrix_variants=$4
  for workload in $matrix_workloads; do
    if [ "$position" = BA ] &&
       { [ "$workload" = raw_order ] || [ "$workload" = chain_trace ] ||
         [ "$workload" = segmented_append ] ||
         [ "$workload" = planned_segmented_append ] ||
         [ "$workload" = awkward_capacity ]; }; then
      run_binary page_scatter "$workload"
      printf '%s\t%s\t%s\t%s\n' "$pair" "$position" "$pair" "$row" \
        >> "$raw_temporary"
    fi
    for variant in $matrix_variants; do
      if [ "$workload" = segment_walk ] &&
         [ "$variant" != composite4 ] && [ "$variant" != composite32 ]; then
        continue
      fi
      run_binary "$variant" "$workload"
      printf '%s\t%s\t%s\t%s\n' "$pair" "$position" "$pair" "$row" \
        >> "$raw_temporary"
    done
    if [ "$position" = AB ] &&
       { [ "$workload" = raw_order ] || [ "$workload" = chain_trace ] ||
         [ "$workload" = segmented_append ] ||
         [ "$workload" = planned_segmented_append ] ||
         [ "$workload" = awkward_capacity ]; }; then
      run_binary page_scatter "$workload"
      printf '%s\t%s\t%s\t%s\n' "$pair" "$position" "$pair" "$row" \
        >> "$raw_temporary"
    fi
    if [ "$workload" = segmented_append ] ||
       [ "$workload" = planned_segmented_append ]; then
      run_binary chain_int "$workload"
      printf '%s\t%s\t%s\t%s\n' "$pair" "$position" "$pair" "$row" \
        >> "$raw_temporary"
    fi
  done
}

# One process warm-up per matrix row; warm-up output is deliberately discarded.
for workload in $workloads; do
  for variant in $variants; do
    if [ "$workload" = segment_walk ] &&
       [ "$variant" != composite4 ] && [ "$variant" != composite32 ]; then
      continue
    fi
    run_binary "$variant" "$workload"
  done
  if [ "$workload" = raw_order ] || [ "$workload" = chain_trace ] ||
     [ "$workload" = segmented_append ] ||
     [ "$workload" = planned_segmented_append ] ||
     [ "$workload" = awkward_capacity ]; then
    run_binary page_scatter "$workload"
  fi
  if [ "$workload" = segmented_append ] ||
     [ "$workload" = planned_segmented_append ]; then
    run_binary chain_int "$workload"
  fi
done

pair=1
while [ "$pair" -le 15 ]; do
  if [ $((pair % 2)) -eq 1 ]; then
    run_matrix "$pair" AB "$workloads" "$variants"
  else
    run_matrix "$pair" BA "$reverse_workloads" "$reverse_variants"
  fi
  pair=$((pair + 1))
done

"$analyzer" "$raw_temporary" "$summary_temporary" \
  "$comparisons_temporary" "$assessment_temporary"

need_extension=$(awk -F '\t' '
  NR > 1 && $7 + 0 > 3 { needed = 1 }
  END { print needed ? 1 : 0 }
' "$summary_temporary")
comparison_extension=$(awk -F '\t' '
  NR > 1 && ($6 + 0 < 0.97 || $6 + 0 > 1.03) { needed = 1 }
  END { print needed ? 1 : 0 }
' "$comparisons_temporary")
if [ "$comparison_extension" -eq 1 ]; then need_extension=1; fi

final_pairs=15
if [ "$need_extension" -eq 1 ]; then
  pair=16
  while [ "$pair" -le 30 ]; do
    if [ $((pair % 2)) -eq 1 ]; then
      run_matrix "$pair" AB "$workloads" "$variants"
    else
      run_matrix "$pair" BA "$reverse_workloads" "$reverse_variants"
    fi
    pair=$((pair + 1))
  done
  final_pairs=30
  "$analyzer" "$raw_temporary" "$summary_temporary" \
    "$comparisons_temporary" "$assessment_temporary"
fi

mv "$raw_temporary" "$raw"
mv "$summary_temporary" "$summary"
mv "$comparisons_temporary" "$comparisons"
mv "$assessment_temporary" "$assessment"

source_head=$(git -C "$repo_root" rev-parse HEAD)
source_status=$(git -C "$repo_root" status --short | sha256sum | awk '{print $1}')
build_root=$(dirname -- "$(dirname -- "$binary")")
cache=$build_root/CMakeCache.txt
compiler=$(awk -F= '$1 ~ /^CMAKE_CXX_COMPILER:/ { print $2; exit }' \
  "$cache" 2>/dev/null || true)
if [ -z "$compiler" ]; then compiler=unknown; fi
model=$(sed -n 's/^model name[[:space:]]*:[[:space:]]*//p' /proc/cpuinfo | sed -n '1p')
governor=unknown
if [ -r "/sys/devices/system/cpu/cpu${cpu}/cpufreq/scaling_governor" ]; then
  governor=$(sed -n '1p' "/sys/devices/system/cpu/cpu${cpu}/cpufreq/scaling_governor")
fi

{
  printf 'field\tvalue\n'
  printf 'schema\tcdra-composite-manifest-v1\n'
  printf 'source_head\t%s\n' "$source_head"
  printf 'source_status_sha256\t%s\n' "$source_status"
  printf 'utc_collected\t%s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)"
  printf 'uname\t%s\n' "$(uname -a)"
  printf 'cpu_model\t%s\n' "$model"
  printf 'cpus_allowed_list\t%s\n' "$allowed"
  printf 'pinned_cpu\t%s\n' "$cpu"
  printf 'cpu_governor\t%s\n' "$governor"
  printf 'compiler\t%s\n' "$compiler"
  if [ "$compiler" != unknown ]; then
    printf 'compiler_version\t%s\n' "$($compiler --version | sed -n '1p')"
  fi
  printf 'binary\t%s\n' "$(readlink -f "$binary")"
  printf 'binary_sha256\t%s\n' "$(sha256sum "$binary" | awk '{print $1}')"
  if [ -r "$cache" ]; then
    for cache_key in CMAKE_BUILD_TYPE CMAKE_CXX_FLAGS \
        CMAKE_CXX_FLAGS_RELEASE OGI_SANITIZER OGI_SANITIZER_EFFECTIVE; do
      cache_value=$(awk -F= -v key="$cache_key" \
        '$1 ~ ("^" key ":") { print $2; exit }' "$cache")
      printf 'cmake:%s\t%s\n' "$cache_key" "$cache_value"
    done
    printf 'cmake_cache_sha256\t%s\n' \
      "$(sha256sum "$cache" | awk '{print $1}')"
  fi
  printf 'iterations\t%s\n' "$iterations"
  printf 'warmups_per_row\t1\n'
  printf 'initial_pairs\t15\n'
  printf 'extension_triggered\t%s\n' "$need_extension"
  printf 'final_pairs\t%s\n' "$final_pairs"
  printf 'schedule\talternating full-matrix AB/BA, independent process per row\n'
  printf 'command_template\tLC_ALL=C taskset -c %s %s VARIANT WORKLOAD %s\n' \
    "$cpu" "$(readlink -f "$binary")" "$iterations"
  printf 'page_advice_policy\tskip for all page-backed variants\n'
  printf 'arena_bytes\t%s\n' "$arena_bytes"
  printf 'leaf_bytes\t%s\n' "$leaf_bytes"
  for artifact in \
      common/experimental/include/ogi/experimental/cdra.hpp \
      common/include/ogi/memory.hpp common/include/ogi/chain.hpp \
      common/bench/bench_cdra_composite.cpp \
      common/bench/analyze_cdra_composite.sh \
      common/bench/run_cdra_composite.sh \
      common/test/test_cdra.cpp \
      common/experimental/test/cdra_strict_compile.cpp \
      common/test/test_page_allocator_concurrency.cpp \
      common/test/test_allocator_sanitizer.cpp \
      common/test/test_cdra_composite_benchmark_analyzer.sh \
      common/experimental/README.md common/doc/PAGE-ALLOCATOR.md \
      common/doc/ALLOCATORS.md common/CMakeLists.txt \
      PLAN-CDRA-COMPOSITE.md; do
    printf 'source_sha256:%s\t%s\n' "$artifact" \
      "$(sha256sum "$repo_root/$artifact" | awk '{print $1}')"
  done
  printf 'raw_sha256\t%s\n' "$(sha256sum "$raw" | awk '{print $1}')"
  printf 'summary_sha256\t%s\n' "$(sha256sum "$summary" | awk '{print $1}')"
  printf 'comparisons_sha256\t%s\n' "$(sha256sum "$comparisons" | awk '{print $1}')"
  printf 'assessment_sha256\t%s\n' "$(sha256sum "$assessment" | awk '{print $1}')"
} > "$manifest"

printf 'retained CDRA evidence:\n  %s\n  %s\n  %s\n  %s\n  %s\n' \
  "$raw" "$summary" "$comparisons" "$assessment" "$manifest"
