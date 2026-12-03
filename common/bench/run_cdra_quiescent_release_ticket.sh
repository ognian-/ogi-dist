#!/bin/sh
set -eu

if [ "$#" -lt 4 ] || [ "$#" -gt 6 ]; then
  echo "usage: $0 FROZEN_GUARD CANDIDATE REBUILT_GUARD OUTPUT_STEM [ITERATIONS [LEAF_BYTES]]" >&2
  exit 2
fi

frozen_guard=$(readlink -f "$1")
candidate=$(readlink -f "$2")
rebuilt_guard=$(readlink -f "$3")
output_stem=$4
iterations=${5:-512}
leaf_bytes=${6:-}
for binary in "$frozen_guard" "$candidate" "$rebuilt_guard"; do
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

reference_leaf=$($frozen_guard --leaf-bytes)
if [ "$($candidate --leaf-bytes)" != "$reference_leaf" ] ||
   [ "$($rebuilt_guard --leaf-bytes)" != "$reference_leaf" ]; then
  echo "release-ticket benchmark leaf geometry mismatch" >&2
  exit 2
fi
if [ -z "$leaf_bytes" ]; then leaf_bytes=$reference_leaf; fi
if [ "$leaf_bytes" != "$reference_leaf" ]; then
  echo "expected leaf bytes $leaf_bytes, binaries report $reference_leaf" >&2
  exit 2
fi
case "$leaf_bytes" in
  4096) expected_guard=2ea64d15f7fba43c081e2587859ffa292e1bb9aa185bf21e793928df3d6e6cf4 ;;
  16384) expected_guard=c72927ce05e661129a0a06148a73a9cda9300ac29f5646bbbdf5566881718976 ;;
  *) echo "leaf bytes must be 4096 or 16384" >&2; exit 2 ;;
esac
if ! cmp -s "$frozen_guard" "$rebuilt_guard"; then
  echo "release-ticket macro-disabled guard binaries differ" >&2
  exit 1
fi
guard_hash=$(sha256sum "$rebuilt_guard" | awk '{print $1}')
if [ "$guard_hash" != "$expected_guard" ]; then
  echo "release-ticket guard hash differs from pre-edit freeze" >&2
  exit 1
fi
if [ "$($frozen_guard --allocator-bytes)" != 224 ] ||
   [ "$($rebuilt_guard --allocator-bytes)" != 224 ]; then
  echo "release-ticket disabled allocator layout changed" >&2
  exit 1
fi

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
analyzer=$script_dir/analyze_cdra_quiescent_release_ticket.sh
raw=${output_stem}-raw.tsv
summary=${output_stem}-summary.tsv
comparisons=${output_stem}-comparisons.tsv
assessment=${output_stem}-assessment.tsv
manifest=${output_stem}-manifest.tsv
mkdir -p "$(dirname -- "$output_stem")"

provenance_files='PLAN-CDRA-QUIESCENT-RELEASE-TICKET.md
common/experimental/include/ogi/experimental/cdra.hpp
common/experimental/include/ogi/experimental/cdra_planned_builder.hpp
common/experimental/test/cdra_strict_compile.cpp
common/experimental/README.md
common/bench/bench_cdra_quiescent_release_ticket.cpp
common/bench/analyze_cdra_quiescent_release_ticket.sh
common/bench/run_cdra_quiescent_release_ticket.sh
common/test/test_cdra.cpp
common/test/test_cdra_frontier.cpp
common/test/test_cdra_planned_builder.cpp
common/test/test_cdra_quiescent_release_ticket.cpp
common/test/test_cdra_quiescent_release_ticket_benchmark_analyzer.sh
common/CMakeLists.txt'

source_bundle_hash() {
  for artifact in $provenance_files; do
    if [ ! -f "$repo_root/$artifact" ]; then
      echo "missing release-ticket provenance source: $artifact" >&2
      return 1
    fi
  done
  for artifact in $provenance_files; do sha256sum "$repo_root/$artifact"; done |
    sha256sum | awk '{print $1}'
}

source_head=$(git -C "$repo_root" rev-parse HEAD)
source_status=$(git -C "$repo_root" status --short | sha256sum | awk '{print $1}')
source_bundle_initial=$(source_bundle_hash)
frozen_hash_initial=$(sha256sum "$frozen_guard" | awk '{print $1}')
candidate_hash_initial=$(sha256sum "$candidate" | awk '{print $1}')
rebuilt_hash_initial=$(sha256sum "$rebuilt_guard" | awk '{print $1}')
analyzer_hash_initial=$(sha256sum "$analyzer" | awk '{print $1}')
runner_hash_initial=$(sha256sum "$0" | awk '{print $1}')
build_root=$(dirname -- "$(dirname -- "$candidate")")
cache=$build_root/CMakeCache.txt
cache_hash_initial=missing
if [ -r "$cache" ]; then
  cache_hash_initial=$(sha256sum "$cache" | awk '{print $1}')
fi

temporary_dir=$(mktemp -d "${TMPDIR:-/tmp}/ogi-cdra-ticket.XXXXXX")
trap 'rm -r -- "$temporary_dir"' EXIT HUP INT TERM
raw_temporary=$temporary_dir/raw.tsv
summary_temporary=$temporary_dir/summary.tsv
comparisons_temporary=$temporary_dir/comparisons.tsv
assessment_temporary=$temporary_dir/assessment.tsv
benchmark_header='schema\tworkload\tscale\tvariant\toperations\telapsed_ns\tprefix_leaves\ttail_leaves\ttotal_leaves\tdecision_released_leaves\tdecision_released_bytes\tlive_elements\toperation_constructors\toperation_copy_moves\toperation_destructors\tretained_pointer_failures\tlive_value_failures\tallocation_calls\trelease_calls\townership_validation_nodes\trelease_parent_nodes\tclaim_preflight_nodes\tclaim_commit_nodes\tsplit_operations\tcoalesce_operations\tgeneration_start\tgeneration_end\tgeneration_delta\tticket_refresh_attempts\tticket_refresh_successes\tticket_release_attempts\tticket_release_successes\tticket_fast_releases\tticket_stale_rejections\tticket_fallback_releases\tticket_target_state_reads\tstale_mutations\tfull_recovery\tchecksum\ttimer_boundaries\tallocator_bytes\tticket_bytes'
printf 'comparison\tpair\tposition\tside\t%b\n' "$benchmark_header" > "$raw_temporary"

allowed=$(sed -n 's/^Cpus_allowed_list:[[:space:]]*//p' /proc/self/status)
cpu=$(printf '%s\n' "$allowed" | sed 's/[-,].*$//')
case "$cpu" in
  *[!0-9]*|'') echo "cannot select a CPU from Cpus_allowed_list=$allowed" >&2; exit 2 ;;
esac

run_binary() {
  selected_binary=$1
  run_workload=$2
  run_variant=$3
  run_scale=$4
  output=$(LC_ALL=C taskset -c "$cpu" "$selected_binary" "$run_workload" \
    "$run_variant" "$run_scale" "$iterations") || {
    echo "release-ticket benchmark failed: workload=$run_workload variant=$run_variant scale=$run_scale" >&2
    exit 1
  }
  header=$(printf '%s\n' "$output" | sed -n '1p')
  row=$(printf '%s\n' "$output" | sed -n '2p')
  expected_header=$(printf '%b' "$benchmark_header")
  if [ "$header" != "$expected_header" ] || [ -z "$row" ] ||
     [ "$(printf '%s\n' "$output" | wc -l | tr -d ' ')" -ne 2 ]; then
    echo "invalid release-ticket benchmark output: workload=$run_workload variant=$run_variant scale=$run_scale" >&2
    exit 1
  fi
}

run_side() {
  comparison_name=$1
  pair=$2
  position=$3
  side=$4
  selected_binary=$5
  run_workload=$6
  run_variant=$7
  run_scale=$8
  run_binary "$selected_binary" "$run_workload" "$run_variant" "$run_scale"
  printf '%s\t%s\t%s\t%s\t%s\n' "$comparison_name" "$pair" "$position" \
    "$side" "$row" >> "$raw_temporary"
}

run_pair() {
  comparison_name=$1
  pair=$2
  scale=$3
  topology=$4
  a_binary=$5
  a_workload=$6
  a_mode=$7
  b_binary=$8
  b_workload=$9
  shift 9
  b_mode=$1
  position=AB
  if [ $((pair % 2)) -eq 0 ]; then position=BA; fi
  a_variant=${a_mode}_${topology}
  b_variant=${b_mode}_${topology}
  if [ "$position" = AB ]; then
    run_side "$comparison_name" "$pair" "$position" A "$a_binary" \
      "$a_workload" "$a_variant" "$scale"
    run_side "$comparison_name" "$pair" "$position" B "$b_binary" \
      "$b_workload" "$b_variant" "$scale"
  else
    run_side "$comparison_name" "$pair" "$position" B "$b_binary" \
      "$b_workload" "$b_variant" "$scale"
    run_side "$comparison_name" "$pair" "$position" A "$a_binary" \
      "$a_workload" "$a_variant" "$scale"
  fi
}

run_complete_pair() {
  pair=$1
  for scale in cache standard; do
    for topology in packed frontier; do
      run_pair hot_ticket_disabled "$pair" "$scale" "$topology" \
        "$candidate" hot ticket "$frozen_guard" hot disabled
      run_pair hot_ticket_enabled "$pair" "$scale" "$topology" \
        "$candidate" hot ticket "$candidate" hot enabled
      run_pair hot_enabled_disabled "$pair" "$scale" "$topology" \
        "$candidate" hot enabled "$frozen_guard" hot disabled
      run_pair exact_ticket_enabled "$pair" "$scale" "$topology" \
        "$candidate" exact_lifecycle ticket "$candidate" exact_lifecycle enabled
      run_pair exact_enabled_disabled "$pair" "$scale" "$topology" \
        "$candidate" exact_lifecycle enabled "$frozen_guard" exact_lifecycle disabled
      run_pair tail_ticket_enabled "$pair" "$scale" "$topology" \
        "$candidate" tail_lifecycle ticket "$candidate" tail_lifecycle enabled
      run_pair tail_ticket_rebuild "$pair" "$scale" "$topology" \
        "$candidate" tail_lifecycle ticket "$frozen_guard" tail_lifecycle rebuild
      run_pair composite_enabled_disabled "$pair" "$scale" "$topology" \
        "$candidate" composite_lifecycle enabled "$frozen_guard" composite_lifecycle disabled
      run_pair refresh_enabled "$pair" "$scale" "$topology" \
        "$candidate" refresh ticket "$candidate" hot enabled
      if [ "$scale" = cache ]; then
        run_pair stale_fallback_enabled "$pair" "$scale" "$topology" \
          "$candidate" stale fallback "$candidate" hot enabled
        run_pair stale_reject_budget "$pair" "$scale" "$topology" \
          "$candidate" stale reject "$candidate" hot enabled
      fi
    done
  done
}

# One untimed warm-up for every command shape.
run_complete_pair 1
sed -n '1p' "$raw_temporary" > "$temporary_dir/header.tsv"
mv "$temporary_dir/header.tsv" "$raw_temporary"

pair=1
while [ "$pair" -le 15 ]; do
  run_complete_pair "$pair"
  pair=$((pair + 1))
done

analyze() {
  "$analyzer" "$raw_temporary" "$summary_temporary" \
    "$comparisons_temporary" "$assessment_temporary"
}
if ! analyze; then
  cp "$raw_temporary" "${output_stem}-invalid-raw.tsv"
  echo "release-ticket analyzer rejected the initial matrix" >&2
  exit 1
fi

need_extension=$(awk -F '\t' 'NR > 1 && $10 + 0 > 3 { needed = 1 }
  END { print needed ? 1 : 0 }' "$summary_temporary")
comparison_extension=$(awk -F '\t' '
function abs(value) { return value < 0 ? -value : value }
NR > 1 &&
  (($1 == "hot_ticket_disabled" &&
    (abs(($8 + 0) - 0.30) <= 0.02 || abs(($9 + 0) + 20) <= 5)) ||
   ($1 == "hot_ticket_enabled" && abs(($8 + 0) - 0.35) <= 0.02) ||
   ($1 == "hot_enabled_disabled" &&
    (abs(($8 + 0) - 1.10) <= 0.02 || abs(($9 + 0) - 10) <= 5)) ||
   ($1 == "exact_ticket_enabled" &&
    (abs(($8 + 0) - 0.70) <= 0.02 || abs(($9 + 0) + 20) <= 5)) ||
   ($1 == "exact_enabled_disabled" &&
    (abs(($8 + 0) - 1.10) <= 0.02 || abs(($9 + 0) - 15) <= 5)) ||
   ($1 == "tail_ticket_enabled" &&
    (abs(($8 + 0) - 0.75) <= 0.02 || abs(($9 + 0) + 50) <= 10)) ||
   ($1 == "tail_ticket_rebuild" &&
    (abs(($8 + 0) - 0.90) <= 0.02 || abs(($9 + 0) + 100) <= 30)) ||
   ($1 == "composite_enabled_disabled" &&
    (abs(($8 + 0) - 1.10) <= 0.02 || abs(($9 + 0) - 25) <= 5)) ||
   ($1 == "refresh_enabled" &&
    (abs(($8 + 0) - 1.20) <= 0.02 || abs(($9 + 0) - 25) <= 5)) ||
   ($1 == "stale_fallback_enabled" &&
    (abs(($8 + 0) - 1.15) <= 0.02 || abs(($9 + 0) - 25) <= 5)) ||
   ($1 == "stale_reject_budget" && abs(($6 + 0) - 30) <= 5)) { needed = 1 }
END { print needed ? 1 : 0 }
' "$comparisons_temporary")
if [ "$comparison_extension" -eq 1 ]; then need_extension=1; fi

final_pairs=15
if [ "$need_extension" -eq 1 ]; then
  pair=16
  while [ "$pair" -le 30 ]; do
    run_complete_pair "$pair"
    pair=$((pair + 1))
  done
  final_pairs=30
  if ! analyze; then
    cp "$raw_temporary" "${output_stem}-invalid-raw.tsv"
    echo "release-ticket analyzer rejected the extended matrix" >&2
    exit 1
  fi
fi

source_bundle_final=$(source_bundle_hash)
frozen_hash_final=$(sha256sum "$frozen_guard" | awk '{print $1}')
candidate_hash_final=$(sha256sum "$candidate" | awk '{print $1}')
rebuilt_hash_final=$(sha256sum "$rebuilt_guard" | awk '{print $1}')
analyzer_hash_final=$(sha256sum "$analyzer" | awk '{print $1}')
runner_hash_final=$(sha256sum "$0" | awk '{print $1}')
cache_hash_final=missing
if [ -r "$cache" ]; then cache_hash_final=$(sha256sum "$cache" | awk '{print $1}'); fi
if [ "$source_bundle_final" != "$source_bundle_initial" ] ||
   [ "$frozen_hash_final" != "$frozen_hash_initial" ] ||
   [ "$candidate_hash_final" != "$candidate_hash_initial" ] ||
   [ "$rebuilt_hash_final" != "$rebuilt_hash_initial" ] ||
   [ "$analyzer_hash_final" != "$analyzer_hash_initial" ] ||
   [ "$runner_hash_final" != "$runner_hash_initial" ] ||
   [ "$cache_hash_final" != "$cache_hash_initial" ] ||
   ! cmp -s "$frozen_guard" "$rebuilt_guard"; then
  echo "release-ticket source, binary, tool, cache, or guard changed during collection" >&2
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
campaign=$(awk -F '\t' '$1 == "campaign" { print $2 }' "$assessment")

{
  printf 'field\tvalue\n'
  printf 'schema\tcdra-quiescent-release-ticket-manifest-v1\n'
  printf 'decision\t%s\n' "$campaign"
  printf 'source_head\t%s\n' "$source_head"
  printf 'source_status_sha256\t%s\n' "$source_status"
  printf 'baseline_head\tddc0848e0feb204a6f734565b479bcd6d3a81175\n'
  printf 'baseline_cdra_header_sha256\tab3e64da56d0909c0c424e17aceb29e379bcba018fa54d0b2949a7a0bc45c538\n'
  printf 'baseline_builder_header_sha256\t0aedbe8af682cf528b22931f8d1cefd573f580769b86072f90a4b686f163e172\n'
  printf 'guard_sha256\t%s\n' "$guard_hash"
  printf 'guard_identity\tpass\n'
  printf 'candidate_sha256\t%s\n' "$candidate_hash_final"
  printf 'candidate_allocator_bytes\t%s\n' "$($candidate --allocator-bytes)"
  printf 'utc_collected\t%s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)"
  printf 'cpu_model\t%s\n' "$model"
  printf 'cpus_allowed_list\t%s\n' "$allowed"
  printf 'pinned_cpu\t%s\n' "$cpu"
  printf 'cpu_governor\t%s\n' "$governor"
  printf 'compiler\t%s\n' "$compiler"
  if [ "$compiler" != unknown ]; then
    printf 'compiler_version\t%s\n' "$("$compiler" --version | sed -n '1p')"
  fi
  printf 'iterations\t%s\n' "$iterations"
  printf 'leaf_bytes\t%s\n' "$leaf_bytes"
  printf 'warmups_per_command_shape\t1\n'
  printf 'initial_pairs\t15\n'
  printf 'extension_triggered\t%s\n' "$need_extension"
  printf 'final_pairs\t%s\n' "$final_pairs"
  printf 'comparison_groups\t40\n'
  printf 'arena_bytes\t4294967296\n'
  printf 'fast_disabled_ratio_gate\t0.30\n'
  printf 'fast_disabled_savings_gate_ns\t20\n'
  printf 'fast_enabled_ratio_gate\t0.35\n'
  printf 'exact_enabled_ratio_gate\t0.70\n'
  printf 'exact_enabled_savings_gate_ns\t20\n'
  printf 'tail_enabled_ratio_gate\t0.75\n'
  printf 'tail_enabled_savings_gate_ns\t50\n'
  printf 'tail_rebuild_ratio_gate\t0.90\n'
  printf 'tail_rebuild_savings_gate_ns\t100\n'
  printf 'decisive_mad_gate_percent\t3\n'
  printf 'analyzer_sha256\t%s\n' "$analyzer_hash_final"
  printf 'runner_sha256\t%s\n' "$runner_hash_final"
  printf 'source_bundle_sha256\t%s\n' "$source_bundle_final"
  printf 'cmake_cache_sha256\t%s\n' "$cache_hash_final"
  printf 'raw_sha256\t%s\n' "$(sha256sum "$raw" | awk '{print $1}')"
  printf 'summary_sha256\t%s\n' "$(sha256sum "$summary" | awk '{print $1}')"
  printf 'comparisons_sha256\t%s\n' "$(sha256sum "$comparisons" | awk '{print $1}')"
  printf 'assessment_sha256\t%s\n' "$(sha256sum "$assessment" | awk '{print $1}')"
  for artifact in $provenance_files; do
    printf 'source:%s\t%s\n' "$artifact" \
      "$(sha256sum "$repo_root/$artifact" | awk '{print $1}')"
  done
} > "$manifest"

printf 'release-ticket evidence wrote %s through %s (%s pairs; %s)\n' \
  "$raw" "$manifest" "$final_pairs" "$campaign"
