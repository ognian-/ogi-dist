#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
analyzer=$script_dir/analyze_cdra_builder_fast_path.sh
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
  echo "taskset is required for pinned CDRA builder measurements" >&2
  exit 2
fi

raw=${output_stem}-raw.tsv
summary=${output_stem}-summary.tsv
comparisons=${output_stem}-comparisons.tsv
assessment=${output_stem}-assessment.tsv
manifest=${output_stem}-manifest.tsv
mkdir -p "$(dirname -- "$output_stem")"
source_head=$(git -C "$repo_root" rev-parse HEAD)
source_status=$(git -C "$repo_root" status --short | sha256sum | awk '{print $1}')
build_root=$(dirname -- "$(dirname -- "$binary")")
cache=$build_root/CMakeCache.txt
provenance_files='common/experimental/include/ogi/experimental/cdra.hpp
common/experimental/include/ogi/experimental/cdra_planned_builder.hpp
common/include/ogi/memory.hpp
common/bench/bench_cdra_topology.cpp
common/bench/bench_cdra_builder_fast_path.cpp
common/bench/analyze_cdra_builder_fast_path.sh
common/bench/run_cdra_builder_fast_path.sh
common/test/test_cdra.cpp
common/test/test_cdra_frontier.cpp
common/test/test_cdra_planned_builder.cpp
common/experimental/test/cdra_strict_compile.cpp
common/test/test_page_allocator_concurrency.cpp
common/test/test_allocator_sanitizer.cpp
common/test/test_cdra_builder_fast_path_benchmark_analyzer.sh
common/experimental/README.md
common/doc/PAGE-ALLOCATOR.md
common/doc/ALLOCATORS.md
common/CMakeLists.txt
PLAN-CDRA-BUILDER-FAST-PATH.md'

source_bundle_hash() {
  for artifact in $provenance_files; do
    if [ ! -f "$repo_root/$artifact" ]; then
      echo "missing provenance source: $artifact" >&2
      return 1
    fi
  done
  for artifact in $provenance_files; do
    sha256sum "$repo_root/$artifact"
  done | sha256sum | awk '{print $1}'
}

source_bundle_initial=$(source_bundle_hash)
binary_hash_initial=$(sha256sum "$binary" | awk '{print $1}')
analyzer_hash_initial=$(sha256sum "$analyzer" | awk '{print $1}')
cache_hash_initial=missing
if [ -r "$cache" ]; then
  cache_hash_initial=$(sha256sum "$cache" | awk '{print $1}')
fi

temporary_dir=$(mktemp -d "${TMPDIR:-/tmp}/ogi-cdra-builder-fast.XXXXXX")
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

benchmark_header='schema\tworkload\tvariant\toperations\telapsed_ns\trequested_bytes\tallocator_requested_bytes\treturned_bytes\tcommitted_bytes\tlive_bytes\tpeak_owned_bytes\tmetadata_bytes\tfrontier_bytes\tbookkeeping_bytes\tdirectory_used_entries\tdirectory_capacity\tdirectory_provisioned_bytes\tsegments_returned\telements_constructed\tcopy_move_constructors\tdestructor_calls\tsaved_pointer_failures\tallocation_calls\trelease_calls\tallocator_plan_attempts\tenvelope_visited_nodes\tfallback_visited_nodes\tclaim_preflight_nodes\tclaim_commit_nodes\trelease_parent_nodes\townership_validation_nodes\tsplit_operations\tcoalesce_operations\tlargest_free_bytes\tlate_large_success\tfull_recovery\tchecksum\tbuilder_plan_attempts\tbuilder_plan_successes\tconstruction_chunk_queries\tconstruction_commits\tbuilder_full_token_validations\tbuilder_cursor_creations\tbuilder_cursor_transitions\tbuilder_segment_inspections\tcoordinate_materializations\tfirst_touch_bytes\ttimer_boundaries'
printf 'pair\tposition\tsample\t%b\n' "$benchmark_header" > "$raw_temporary"

variants='builder_packed legacy_packed builder_frontier legacy_frontier raw_packed raw_frontier page'
reverse_variants='page raw_frontier raw_packed legacy_frontier builder_frontier legacy_packed builder_packed'
workloads='layout segment_query acquire fragmented_acquire coordinate_materialize ownership_validate construct_cold construct_warm construction_state seal cursor_create cursor_traverse reverse_destroy release_empty release_constructed first_touch lifecycle cursor_lifecycle'
reverse_workloads='cursor_lifecycle lifecycle first_touch release_constructed release_empty reverse_destroy cursor_traverse cursor_create seal construction_state construct_warm construct_cold ownership_validate coordinate_materialize fragmented_acquire acquire segment_query layout'

applicable() {
  case "$1:$2" in
    layout:builder_packed) return 0 ;;
    layout:*|segment_query:legacy_*|segment_query:raw_*|segment_query:page) return 1 ;;
    segment_query:builder_packed|segment_query:builder_frontier) return 0 ;;
    acquire:*|fragmented_acquire:*|release_empty:*|lifecycle:*|cursor_lifecycle:*) return 0 ;;
    reverse_destroy:raw_packed|reverse_destroy:raw_frontier|reverse_destroy:page) return 0 ;;
    reverse_destroy:*) return 1 ;;
    construction_state:builder_packed|construction_state:builder_frontier) return 0 ;;
    construction_state:*) return 1 ;;
    seal:builder_packed|seal:builder_frontier) return 0 ;;
    seal:*) return 1 ;;
    coordinate_materialize:legacy_*|ownership_validate:legacy_*|construct_cold:legacy_*|construct_warm:legacy_*|seal:legacy_*|cursor_create:legacy_*|cursor_traverse:legacy_*|release_constructed:legacy_*|first_touch:legacy_*) return 1 ;;
    coordinate_materialize:*|ownership_validate:*|construct_cold:*|construct_warm:*|seal:*|cursor_create:*|cursor_traverse:*|release_constructed:*|first_touch:*) return 0 ;;
    *) return 1 ;;
  esac
}

run_binary() {
  run_variant=$1
  run_workload=$2
  output=$(LC_ALL=C taskset -c "$cpu" "$binary" "$run_variant" \
    "$run_workload" "$iterations") || {
    echo "CDRA builder benchmark failed: variant=$run_variant workload=$run_workload" >&2
    exit 1
  }
  header=$(printf '%s\n' "$output" | sed -n '1p')
  row=$(printf '%s\n' "$output" | sed -n '2p')
  expected_header=$(printf '%b' "$benchmark_header")
  if [ "$header" != "$expected_header" ] || [ -z "$row" ] ||
     [ "$(printf '%s\n' "$output" | wc -l | tr -d ' ')" -ne 2 ]; then
    echo "invalid CDRA builder output: variant=$run_variant workload=$run_workload" >&2
    exit 1
  fi
}

run_matrix() {
  pair=$1
  position=$2
  matrix_workloads=$3
  matrix_variants=$4
  for workload in $matrix_workloads; do
    for variant in $matrix_variants; do
      if ! applicable "$workload" "$variant"; then continue; fi
      run_binary "$variant" "$workload"
      printf '%s\t%s\t%s\t%s\n' "$pair" "$position" "$pair" "$row" \
        >> "$raw_temporary"
    done
  done
}

# One independent-process warm-up for every applicable row.
for workload in $workloads; do
  for variant in $variants; do
    if applicable "$workload" "$variant"; then
      run_binary "$variant" "$workload"
    fi
  done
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

if ! "$analyzer" "$raw_temporary" "$summary_temporary" \
    "$comparisons_temporary" "$assessment_temporary"; then
  cp "$raw_temporary" "${output_stem}-rejected-raw.tsv"
  cp "$summary_temporary" "${output_stem}-rejected-summary.tsv"
  cp "$comparisons_temporary" "${output_stem}-rejected-comparisons.tsv"
  cp "$assessment_temporary" "${output_stem}-rejected-assessment.tsv"
  echo "analyzer rejected the initial matrix; diagnostic rows retained with -rejected" >&2
  exit 1
fi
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
  if ! "$analyzer" "$raw_temporary" "$summary_temporary" \
      "$comparisons_temporary" "$assessment_temporary"; then
    cp "$raw_temporary" "${output_stem}-rejected-raw.tsv"
    cp "$summary_temporary" "${output_stem}-rejected-summary.tsv"
    cp "$comparisons_temporary" "${output_stem}-rejected-comparisons.tsv"
    cp "$assessment_temporary" "${output_stem}-rejected-assessment.tsv"
    echo "analyzer rejected the extended matrix; diagnostic rows retained with -rejected" >&2
    exit 1
  fi
fi

source_bundle_final=$(source_bundle_hash)
source_head_final=$(git -C "$repo_root" rev-parse HEAD)
source_status_final=$(git -C "$repo_root" status --short | sha256sum | awk '{print $1}')
binary_hash_final=$(sha256sum "$binary" | awk '{print $1}')
analyzer_hash_final=$(sha256sum "$analyzer" | awk '{print $1}')
cache_hash_final=missing
if [ -r "$cache" ]; then
  cache_hash_final=$(sha256sum "$cache" | awk '{print $1}')
fi
if [ "$source_head_final" != "$source_head" ] ||
   [ "$source_status_final" != "$source_status" ] ||
   [ "$source_bundle_final" != "$source_bundle_initial" ] ||
   [ "$binary_hash_final" != "$binary_hash_initial" ] ||
   [ "$analyzer_hash_final" != "$analyzer_hash_initial" ] ||
   [ "$cache_hash_final" != "$cache_hash_initial" ]; then
  echo "source, binary, analyzer, or CMake cache changed during collection" >&2
  exit 1
fi

mv "$raw_temporary" "$raw"
mv "$summary_temporary" "$summary"
mv "$comparisons_temporary" "$comparisons"
mv "$assessment_temporary" "$assessment"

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
  printf 'schema\tcdra-builder-fast-manifest-v1\n'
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
    printf 'compiler_version\t%s\n' "$("$compiler" --version | sed -n '1p')"
  fi
  printf 'binary\t%s\n' "$(readlink -f "$binary")"
  printf 'binary_sha256\t%s\n' "$binary_hash_final"
  printf 'analysis_source_sha256\t%s\n' "$analyzer_hash_final"
  printf 'source_bundle_sha256\t%s\n' "$source_bundle_final"
  if [ -r "$cache" ]; then
    for cache_key in CMAKE_BUILD_TYPE CMAKE_CXX_FLAGS \
        CMAKE_CXX_FLAGS_RELEASE OGI_SANITIZER OGI_SANITIZER_EFFECTIVE; do
      cache_value=$(awk -F= -v key="$cache_key" \
        '$1 ~ ("^" key ":") { print $2; exit }' "$cache")
      printf 'cmake:%s\t%s\n' "$cache_key" "$cache_value"
    done
    printf 'cmake_cache_sha256\t%s\n' "$cache_hash_final"
  fi
  printf 'iterations\t%s\n' "$iterations"
  printf 'warmups_per_row\t1\n'
  printf 'initial_pairs\t15\n'
  printf 'extension_triggered\t%s\n' "$need_extension"
  printf 'final_pairs\t%s\n' "$final_pairs"
  printf 'applicable_groups\t85\n'
  printf 'schedule\talternating full-matrix AB/BA, independent process per row\n'
  printf 'command_template\tLC_ALL=C taskset -c %s %s VARIANT WORKLOAD %s\n' \
    "$cpu" "$(readlink -f "$binary")" "$iterations"
  printf 'page_advice_policy\tskip for page-backed variants\n'
  printf 'diagnostics_boundary\trecovery and allocator snapshots outside application timers\n'
  printf 'arena_bytes\t%s\n' "$arena_bytes"
  printf 'leaf_bytes\t%s\n' "$leaf_bytes"
  for artifact in $provenance_files; do
    printf 'source_sha256:%s\t%s\n' "$artifact" \
      "$(sha256sum "$repo_root/$artifact" | awk '{print $1}')"
  done
  printf 'raw_sha256\t%s\n' "$(sha256sum "$raw" | awk '{print $1}')"
  printf 'summary_sha256\t%s\n' "$(sha256sum "$summary" | awk '{print $1}')"
  printf 'comparisons_sha256\t%s\n' "$(sha256sum "$comparisons" | awk '{print $1}')"
  printf 'assessment_sha256\t%s\n' "$(sha256sum "$assessment" | awk '{print $1}')"
} > "$manifest"

printf 'retained CDRA builder fast-path evidence:\n  %s\n  %s\n  %s\n  %s\n  %s\n' \
  "$raw" "$summary" "$comparisons" "$assessment" "$manifest"
