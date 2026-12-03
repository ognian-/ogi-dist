#!/bin/sh
set -eu

if [ "$#" -lt 3 ] || [ "$#" -gt 5 ]; then
  echo "usage: $0 BASELINE_BINARY CANDIDATE_BINARY OUTPUT_STEM [ITERATIONS [LEAF_BYTES]]" >&2
  exit 2
fi

baseline_binary=$(readlink -f "$1")
candidate_binary=$(readlink -f "$2")
output_stem=$3
iterations=${4:-512}
leaf_bytes=${5:-}

for binary in "$baseline_binary" "$candidate_binary"; do
  if [ ! -x "$binary" ]; then
    echo "benchmark is not executable: $binary" >&2
    exit 2
  fi
done
case "$iterations" in
  *[!0-9]*|'') echo "iterations must be a positive integer" >&2; exit 2 ;;
esac
if [ "$iterations" -eq 0 ]; then
  echo "iterations must be non-zero" >&2
  exit 2
fi

baseline_leaf=$($baseline_binary --leaf-bytes)
candidate_leaf=$($candidate_binary --leaf-bytes)
if [ "$baseline_leaf" != "$candidate_leaf" ]; then
  echo "baseline/candidate leaf geometry mismatch" >&2
  exit 2
fi
if [ -z "$leaf_bytes" ]; then leaf_bytes=$candidate_leaf; fi
if [ "$leaf_bytes" != "$candidate_leaf" ]; then
  echo "expected leaf bytes $leaf_bytes, binary reports $candidate_leaf" >&2
  exit 2
fi
case "$leaf_bytes" in
  4096) ratio_gate=0.97; savings_gate=35 ;;
  16384) ratio_gate=0.98; savings_gate=20 ;;
  *) echo "leaf bytes must be 4096 or 16384" >&2; exit 2 ;;
esac

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
analyzer=$script_dir/analyze_cdra_builder_empty_release.sh
raw=${output_stem}-raw.tsv
summary=${output_stem}-summary.tsv
comparisons=${output_stem}-comparisons.tsv
assessment=${output_stem}-assessment.tsv
manifest=${output_stem}-manifest.tsv
mkdir -p "$(dirname -- "$output_stem")"

source_head=$(git -C "$repo_root" rev-parse HEAD)
source_status=$(git -C "$repo_root" status --short | sha256sum | awk '{print $1}')
build_root=$(dirname -- "$(dirname -- "$candidate_binary")")
cache=$build_root/CMakeCache.txt
provenance_files='common/experimental/include/ogi/experimental/cdra.hpp
common/experimental/include/ogi/experimental/cdra_planned_builder.hpp
common/include/ogi/memory.hpp
common/bench/bench_cdra_topology.cpp
common/bench/bench_cdra_builder_fast_path.cpp
common/bench/bench_cdra_builder_teardown.cpp
common/bench/bench_cdra_builder_empty_release.cpp
common/bench/analyze_cdra_builder_empty_release.sh
common/bench/run_cdra_builder_empty_release.sh
common/test/test_cdra.cpp
common/test/test_cdra_frontier.cpp
common/test/test_cdra_planned_builder.cpp
common/experimental/test/cdra_strict_compile.cpp
common/test/test_page_allocator_concurrency.cpp
common/test/test_allocator_sanitizer.cpp
common/test/test_cdra_builder_empty_release_benchmark_analyzer.sh
common/experimental/README.md
common/CMakeLists.txt
PLAN-CDRA-BUILDER-EMPTY-RELEASE.md'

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
baseline_hash_initial=$(sha256sum "$baseline_binary" | awk '{print $1}')
candidate_hash_initial=$(sha256sum "$candidate_binary" | awk '{print $1}')
analyzer_hash_initial=$(sha256sum "$analyzer" | awk '{print $1}')
runner_hash_initial=$(sha256sum "$0" | awk '{print $1}')
cache_hash_initial=missing
if [ -r "$cache" ]; then
  cache_hash_initial=$(sha256sum "$cache" | awk '{print $1}')
fi

temporary_dir=$(mktemp -d "${TMPDIR:-/tmp}/ogi-cdra-builder-empty.XXXXXX")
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

benchmark_header='schema\tworkload\tscale\tvariant\tvalue_kind\toperations\telapsed_ns\trequested_bytes\tallocated_bytes\tlive_bytes\tpeak_owned_bytes\tmetadata_bytes\tfrontier_bytes\tbookkeeping_bytes\tdirectory_entries\tdirectory_capacity\tdirectory_bytes\tsegments\tplanned_elements\tconstructed_elements\tdestroyed_elements\tcopy_move_constructors\tdestructor_calls\tsaved_pointer_failures\tallocation_calls\trelease_calls\tallocator_plan_attempts\townership_validation_nodes\trelease_parent_nodes\tsplit_operations\tcoalesce_operations\tbuilder_full_token_validations\tcomplete_validation_passes\tvalidation_publications\tstate_resets\tlargest_free_bytes\tlate_large_success\tfull_recovery\tchecksum\ttimer_boundaries'
printf 'pair\tposition\tsample\t%b\n' "$benchmark_header" > "$raw_temporary"

scales='small cache standard'
reverse_scales='standard cache small'
workloads='release_empty release_full lifecycle'
reverse_workloads='lifecycle release_full release_empty'
variants='direct_pair_packed direct_pair_frontier actual_baseline_packed actual_candidate_packed actual_baseline_frontier actual_candidate_frontier raw_packed raw_frontier page live_baseline live_candidate'
reverse_variants='live_candidate live_baseline page raw_frontier raw_packed actual_candidate_frontier actual_baseline_frontier actual_candidate_packed actual_baseline_packed direct_pair_frontier direct_pair_packed'

applicable() {
  case "$1:$2:$3" in
    release_empty:*:direct_pair_*|release_empty:*:actual_*|release_empty:*:raw_*|release_empty:*:page) return 0 ;;
    release_full:small:*|lifecycle:small:*) return 1 ;;
    release_full:*:live_*|lifecycle:*:live_*) return 0 ;;
    *) return 1 ;;
  esac
}

binary_for_variant() {
  case "$1" in
    actual_baseline_*|live_baseline) printf '%s\n' "$baseline_binary" ;;
    *) printf '%s\n' "$candidate_binary" ;;
  esac
}

run_binary() {
  run_variant=$1
  run_workload=$2
  run_scale=$3
  run_position=${4:-AB}
  selected_binary=$(binary_for_variant "$run_variant")
  selector=$run_variant
  expected_lines=2
  case "$run_variant" in
    direct_pair_*)
      case "$run_position" in
        AB) selector=${run_variant}_ab ;;
        BA) selector=${run_variant}_ba ;;
        *) echo "invalid pair position: $run_position" >&2; exit 2 ;;
      esac
      expected_lines=3
      ;;
  esac
  output=$(LC_ALL=C taskset -c "$cpu" "$selected_binary" "$selector" \
    "$run_workload" "$run_scale" "$iterations") || {
    echo "CDRA empty-release benchmark failed: variant=$run_variant workload=$run_workload scale=$run_scale" >&2
    exit 1
  }
  header=$(printf '%s\n' "$output" | sed -n '1p')
  row=$(printf '%s\n' "$output" | sed -n '2p')
  extra_row=$(printf '%s\n' "$output" | sed -n '3p')
  expected_header=$(printf '%b' "$benchmark_header")
  if [ "$header" != "$expected_header" ] || [ -z "$row" ] ||
     [ "$(printf '%s\n' "$output" | wc -l | tr -d ' ')" -ne "$expected_lines" ] ||
     { [ "$expected_lines" -eq 3 ] && [ -z "$extra_row" ]; }; then
    echo "invalid CDRA empty-release output: variant=$run_variant workload=$run_workload scale=$run_scale" >&2
    exit 1
  fi
}

run_matrix() {
  pair=$1
  position=$2
  matrix_scales=$3
  matrix_workloads=$4
  matrix_variants=$5
  for scale in $matrix_scales; do
    for workload in $matrix_workloads; do
      for variant in $matrix_variants; do
        if ! applicable "$workload" "$scale" "$variant"; then continue; fi
        run_binary "$variant" "$workload" "$scale" "$position"
        printf '%s\t%s\t%s\t%s\n' "$pair" "$position" "$pair" "$row" \
          >> "$raw_temporary"
        if [ -n "$extra_row" ]; then
          printf '%s\t%s\t%s\t%s\n' "$pair" "$position" "$pair" \
            "$extra_row" >> "$raw_temporary"
        fi
      done
    done
  done
}

# One discarded independent-process warm-up per group.
for scale in $scales; do
  for workload in $workloads; do
    for variant in $variants; do
      if applicable "$workload" "$scale" "$variant"; then
        run_binary "$variant" "$workload" "$scale" AB
      fi
    done
  done
done

pair=1
while [ "$pair" -le 15 ]; do
  if [ $((pair % 2)) -eq 1 ]; then
    run_matrix "$pair" AB "$scales" "$workloads" "$variants"
  else
    run_matrix "$pair" BA "$reverse_scales" "$reverse_workloads" "$reverse_variants"
  fi
  pair=$((pair + 1))
done

analyze() {
  CDRA_EMPTY_RATIO_GATE=$ratio_gate \
  CDRA_EMPTY_SAVINGS_GATE_NS=$savings_gate \
    "$analyzer" "$raw_temporary" "$summary_temporary" \
      "$comparisons_temporary" "$assessment_temporary"
}
if ! analyze; then
  cp "$raw_temporary" "${output_stem}-rejected-raw.tsv"
  cp "$summary_temporary" "${output_stem}-rejected-summary.tsv"
  cp "$comparisons_temporary" "${output_stem}-rejected-comparisons.tsv"
  cp "$assessment_temporary" "${output_stem}-rejected-assessment.tsv"
  echo "analyzer rejected the initial matrix; diagnostics retained with -rejected" >&2
  exit 1
fi

need_extension=$(awk -F '\t' -v gate="$ratio_gate" '
  NR > 1 && (($1 == "release_empty" && ($2 == "cache" || $2 == "standard") &&
             ($3 ~ /^direct_/ || $3 ~ /^actual_/)) ||
            (($1 == "release_full" || $1 == "lifecycle") &&
             ($2 == "cache" || $2 == "standard"))) && $9 + 0 > 3 { needed = 1 }
  END { print needed ? 1 : 0 }
' "$summary_temporary")
comparison_extension=$(awk -F '\t' -v gate="$ratio_gate" '
  function abs(v) { return v < 0 ? -v : v }
  NR > 1 && $1 == "release_empty" && ($2 == "cache" || $2 == "standard") &&
      ($3 ~ /^direct_single_/ || $3 ~ /^actual_candidate_/) &&
      abs(($7 + 0) - gate) <= 0.02 { needed = 1 }
  NR > 1 && ($1 == "release_full" || $1 == "lifecycle") &&
      abs(($7 + 0) - 1) > 0.02 { needed = 1 }
  END { print needed ? 1 : 0 }
' "$comparisons_temporary")
if [ "$comparison_extension" -eq 1 ]; then need_extension=1; fi

final_pairs=15
if [ "$need_extension" -eq 1 ]; then
  pair=16
  while [ "$pair" -le 30 ]; do
    if [ $((pair % 2)) -eq 1 ]; then
      run_matrix "$pair" AB "$scales" "$workloads" "$variants"
    else
      run_matrix "$pair" BA "$reverse_scales" "$reverse_workloads" "$reverse_variants"
    fi
    pair=$((pair + 1))
  done
  final_pairs=30
  if ! analyze; then
    cp "$raw_temporary" "${output_stem}-rejected-raw.tsv"
    cp "$summary_temporary" "${output_stem}-rejected-summary.tsv"
    cp "$comparisons_temporary" "${output_stem}-rejected-comparisons.tsv"
    cp "$assessment_temporary" "${output_stem}-rejected-assessment.tsv"
    echo "analyzer rejected the extended matrix; diagnostics retained with -rejected" >&2
    exit 1
  fi
fi

source_bundle_final=$(source_bundle_hash)
source_head_final=$(git -C "$repo_root" rev-parse HEAD)
source_status_final=$(git -C "$repo_root" status --short | sha256sum | awk '{print $1}')
baseline_hash_final=$(sha256sum "$baseline_binary" | awk '{print $1}')
candidate_hash_final=$(sha256sum "$candidate_binary" | awk '{print $1}')
analyzer_hash_final=$(sha256sum "$analyzer" | awk '{print $1}')
runner_hash_final=$(sha256sum "$0" | awk '{print $1}')
cache_hash_final=missing
if [ -r "$cache" ]; then cache_hash_final=$(sha256sum "$cache" | awk '{print $1}'); fi
if [ "$source_head_final" != "$source_head" ] ||
   [ "$source_status_final" != "$source_status" ] ||
   [ "$source_bundle_final" != "$source_bundle_initial" ] ||
   [ "$baseline_hash_final" != "$baseline_hash_initial" ] ||
   [ "$candidate_hash_final" != "$candidate_hash_initial" ] ||
   [ "$analyzer_hash_final" != "$analyzer_hash_initial" ] ||
   [ "$runner_hash_final" != "$runner_hash_initial" ] ||
   [ "$cache_hash_final" != "$cache_hash_initial" ]; then
  echo "source, binaries, tools, or CMake cache changed during collection" >&2
  exit 1
fi

mv "$raw_temporary" "$raw"
mv "$summary_temporary" "$summary"
mv "$comparisons_temporary" "$comparisons"
mv "$assessment_temporary" "$assessment"

compiler=$(awk -F= '$1 ~ /^CMAKE_CXX_COMPILER:/ { print $2; exit }' "$cache" 2>/dev/null || true)
if [ -z "$compiler" ]; then compiler=unknown; fi
model=$(sed -n 's/^model name[[:space:]]*:[[:space:]]*//p' /proc/cpuinfo | sed -n '1p')
governor=unknown
if [ -r "/sys/devices/system/cpu/cpu${cpu}/cpufreq/scaling_governor" ]; then
  governor=$(sed -n '1p' "/sys/devices/system/cpu/cpu${cpu}/cpufreq/scaling_governor")
fi
production_header_hash=$(sha256sum "$repo_root/common/experimental/include/ogi/experimental/cdra_planned_builder.hpp" | awk '{print $1}')

{
  printf 'field\tvalue\n'
  printf 'schema\tcdra-builder-empty-release-manifest-v1\n'
  printf 'source_head\t%s\n' "$source_head"
  printf 'source_status_sha256\t%s\n' "$source_status"
  printf 'baseline_source_head\t39317af53dd7bea70885089dac3ec01610c0e73b\n'
  printf 'baseline_header_sha256\tdca3ccec778b6bbabd41c742502437a39f7cd127a3ef38a337cb74d362c3eb15\n'
  printf 'production_header_sha256\t%s\n' "$production_header_hash"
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
  printf 'baseline_binary\t%s\n' "$baseline_binary"
  printf 'baseline_binary_sha256\t%s\n' "$baseline_hash_final"
  printf 'candidate_binary\t%s\n' "$candidate_binary"
  printf 'candidate_binary_sha256\t%s\n' "$candidate_hash_final"
  printf 'analysis_source_sha256\t%s\n' "$analyzer_hash_final"
  printf 'runner_source_sha256\t%s\n' "$runner_hash_final"
  printf 'source_bundle_sha256\t%s\n' "$source_bundle_final"
  if [ -r "$cache" ]; then
    for cache_key in CMAKE_BUILD_TYPE CMAKE_CXX_FLAGS CMAKE_CXX_FLAGS_RELEASE OGI_SANITIZER OGI_SANITIZER_EFFECTIVE; do
      cache_value=$(awk -F= -v key="$cache_key" '$1 ~ ("^" key ":") { print $2; exit }' "$cache")
      printf 'cmake:%s\t%s\n' "$cache_key" "$cache_value"
    done
    printf 'cmake_cache_sha256\t%s\n' "$cache_hash_final"
  fi
  printf 'iterations\t%s\n' "$iterations"
  printf 'leaf_bytes\t%s\n' "$leaf_bytes"
  printf 'ratio_gate\t%s\n' "$ratio_gate"
  printf 'savings_gate_ns\t%s\n' "$savings_gate"
  printf 'warmups_per_group\t1\n'
  printf 'initial_pairs\t15\n'
  printf 'extension_triggered\t%s\n' "$need_extension"
  printf 'final_pairs\t%s\n' "$final_pairs"
  printf 'applicable_groups\t41\n'
  printf 'arena_bytes\t%s\n' "$((1 << 32))"
  printf 'raw_sha256\t%s\n' "$(sha256sum "$raw" | awk '{print $1}')"
  printf 'summary_sha256\t%s\n' "$(sha256sum "$summary" | awk '{print $1}')"
  printf 'comparisons_sha256\t%s\n' "$(sha256sum "$comparisons" | awk '{print $1}')"
  printf 'assessment_sha256\t%s\n' "$(sha256sum "$assessment" | awk '{print $1}')"
  for artifact in $provenance_files; do
    printf 'source:%s\t%s\n' "$artifact" "$(sha256sum "$repo_root/$artifact" | awk '{print $1}')"
  done
} > "$manifest"

printf 'wrote %s, %s, %s, %s, and %s (%s samples/group)\n' \
  "$raw" "$summary" "$comparisons" "$assessment" "$manifest" "$final_pairs"
