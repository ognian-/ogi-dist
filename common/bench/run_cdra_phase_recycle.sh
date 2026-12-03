#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
analyzer=$script_dir/analyze_cdra_phase_recycle.sh

if [ "$#" -ne 6 ]; then
  echo "usage: $0 FROZEN_GUARD CANDIDATE REBUILT_GUARD OUTPUT_STEM ITERATIONS LEAF_BYTES" >&2
  exit 2
fi

frozen=$1
candidate=$2
rebuilt=$3
output_stem=$4
iterations=$5
leaf_bytes=$6
case "$iterations" in
  *[!0-9]*|'') echo "ITERATIONS must be a positive integer" >&2; exit 2 ;;
  0) echo "ITERATIONS must be non-zero" >&2; exit 2 ;;
esac
case "$leaf_bytes" in
  4096|16384) ;;
  *) echo "LEAF_BYTES must be 4096 or 16384" >&2; exit 2 ;;
esac
for binary in "$frozen" "$candidate" "$rebuilt"; do
  if [ ! -x "$binary" ]; then
    echo "benchmark binary is not executable: $binary" >&2
    exit 2
  fi
  if [ "$("$binary" --leaf-bytes)" != "$leaf_bytes" ]; then
    echo "binary leaf geometry mismatch: $binary" >&2
    exit 2
  fi
done
if [ "$("$frozen" --feature)" != 0 ] ||
   [ "$("$rebuilt" --feature)" != 0 ] ||
   [ "$("$candidate" --feature)" != 1 ]; then
  echo "phase-recycle feature identity mismatch" >&2
  exit 2
fi
expected_layouts=$(printf '224\t216\t24\t64\t40')
for binary in "$frozen" "$candidate" "$rebuilt"; do
  if [ "$("$binary" --layouts)" != "$expected_layouts" ]; then
    echo "phase-recycle layout gate mismatch: $binary" >&2
    exit 2
  fi
done
if [ ! -x "$analyzer" ]; then
  echo "phase-recycle analyzer is not executable" >&2
  exit 2
fi
if ! command -v taskset >/dev/null 2>&1; then
  echo "taskset is required for pinned phase measurements" >&2
  exit 2
fi

guard_hash=$(sha256sum "$frozen" | awk '{print $1}')
rebuilt_hash=$(sha256sum "$rebuilt" | awk '{print $1}')
if [ "$guard_hash" != "$rebuilt_hash" ]; then
  echo "macro-disabled phase guard binary drift" >&2
  exit 1
fi

raw=${output_stem}-raw.tsv
summary=${output_stem}-summary.tsv
comparisons=${output_stem}-comparisons.tsv
assessment=${output_stem}-assessment.tsv
manifest=${output_stem}-manifest.tsv
mkdir -p "$(dirname -- "$output_stem")"

provenance_files='common/experimental/include/ogi/experimental/cdra.hpp
common/experimental/include/ogi/experimental/cdra_planned_builder.hpp
common/include/ogi/memory.hpp
common/bench/bench_cdra_topology.cpp
common/bench/bench_cdra_phase_recycle.cpp
common/bench/analyze_cdra_phase_recycle.sh
common/bench/run_cdra_phase_recycle.sh
common/test/test_cdra_phase_recycle.cpp
common/test/test_cdra_phase_recycle_benchmark_analyzer.sh
common/experimental/test/cdra_phase_recycle_strict.cpp
common/CMakeLists.txt
PLAN-CDRA-PHASE-RECYCLE.md'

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

source_head=$(git -C "$repo_root" rev-parse HEAD)
source_status=$(git -C "$repo_root" status --short | sha256sum | awk '{print $1}')
source_bundle=$(source_bundle_hash)
candidate_hash=$(sha256sum "$candidate" | awk '{print $1}')
analyzer_hash=$(sha256sum "$analyzer" | awk '{print $1}')
runner_hash=$(sha256sum "$0" | awk '{print $1}')
build_root=$(dirname -- "$(dirname -- "$candidate")")
cache=$build_root/CMakeCache.txt
cache_hash=missing
if [ -r "$cache" ]; then cache_hash=$(sha256sum "$cache" | awk '{print $1}'); fi

temporary_dir=$(mktemp -d "${TMPDIR:-/tmp}/ogi-cdra-phase.XXXXXX")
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

benchmark_header='schema\tworkload\tscale\toccupancy\treuse\tvariant\toperations\telapsed_ns\tenvelope_leaves\tlive_leaves\tsegment_count\tinner_cycles\tallocation_calls\trelease_calls\trecycle_calls\tpeak_reserved_bytes\tpeak_live_bytes\treserved_per_live_milli\tplan_attempts\tenvelope_visited_nodes\tfallback_visited_nodes\tclaim_preflight_nodes\tclaim_commit_nodes\townership_validation_nodes\trelease_parent_nodes\tsplit_operations\tcoalesce_operations\tdirectory_bytes\tallocator_bytes\tbuilder_bytes\tbump_bytes\toperation_constructors\toperation_copy_moves\toperation_destructors\tstable_address_failures\tlive_value_failures\tglobal_mutation_failures\tfull_recovery\tchecksum\ttimer_boundaries'
printf 'comparison\tpair\tposition\tside\t%b\n' "$benchmark_header" > "$raw_temporary"

comparisons_list='phase_rebuild phase_exact phase_bump isolation_rebuild value_phase_rebuild'
reverse_comparisons='value_phase_rebuild isolation_rebuild phase_bump phase_exact phase_rebuild'
scales='cache standard'
reverse_scales='standard cache'
occupancies='half high'
reverse_occupancies='high half'
reuses='1 4 16'
reverse_reuses='16 4 1'
topologies='packed frontier'
reverse_topologies='frontier packed'

applicable() {
  case "$1" in
    phase_rebuild|phase_exact|phase_bump) return 0 ;;
    isolation_rebuild) [ "$3" = high ] && [ "$4" = 4 ] ;;
    value_phase_rebuild) [ "$3" = high ] && [ "$4" = 16 ] ;;
    *) return 1 ;;
  esac
}

select_command() {
  selected_comparison=$1
  selected_side=$2
  selected_topology=$3
  selected_binary=$candidate
  case "$selected_comparison:$selected_side" in
    phase_rebuild:A|phase_exact:A|phase_bump:A)
      selected_variant=phase_$selected_topology ;;
    phase_rebuild:B)
      selected_variant=rebuild_$selected_topology ;;
    phase_exact:B)
      selected_variant=exact_$selected_topology ;;
    phase_bump:B)
      selected_variant=bump_$selected_topology ;;
    isolation_rebuild:A)
      selected_variant=rebuild_$selected_topology ;;
    isolation_rebuild:B)
      selected_binary=$frozen; selected_variant=rebuild_$selected_topology ;;
    value_phase_rebuild:A)
      selected_variant=value_phase_$selected_topology ;;
    value_phase_rebuild:B)
      selected_variant=value_rebuild_$selected_topology ;;
    *) return 1 ;;
  esac
}

run_one() {
  run_comparison=$1
  run_side=$2
  run_scale=$3
  run_occupancy=$4
  run_reuse=$5
  run_topology=$6
  select_command "$run_comparison" "$run_side" "$run_topology"
  output=$(LC_ALL=C taskset -c "$cpu" "$selected_binary" \
    "$selected_variant" "$run_scale" "$run_occupancy" "$run_reuse" \
    "$iterations") || {
    echo "benchmark failed: $run_comparison/$run_side/$run_scale/$run_occupancy/$run_reuse/$run_topology" >&2
    exit 1
  }
  header=$(printf '%s\n' "$output" | sed -n '1p')
  row=$(printf '%s\n' "$output" | sed -n '2p')
  if [ "$header" != "$(printf '%b' "$benchmark_header")" ] ||
     [ -z "$row" ] ||
     [ "$(printf '%s\n' "$output" | wc -l | tr -d ' ')" -ne 2 ]; then
    echo "invalid benchmark output: $run_comparison/$run_side/$run_scale/$run_occupancy/$run_reuse/$run_topology" >&2
    exit 1
  fi
}

# One independent-process warm-up per distinct command shape.
for comparison in $comparisons_list; do
  for scale in $scales; do
    for occupancy in $occupancies; do
      for reuse in $reuses; do
        for topology in $topologies; do
          if applicable "$comparison" "$scale" "$occupancy" "$reuse"; then
            run_one "$comparison" A "$scale" "$occupancy" "$reuse" "$topology"
            run_one "$comparison" B "$scale" "$occupancy" "$reuse" "$topology"
          fi
        done
      done
    done
  done
done

run_matrix() {
  pair=$1
  position=$2
  matrix_comparisons=$3
  matrix_scales=$4
  matrix_occupancies=$5
  matrix_reuses=$6
  matrix_topologies=$7
  if [ "$position" = AB ]; then sides='A B'; else sides='B A'; fi
  for comparison in $matrix_comparisons; do
    for scale in $matrix_scales; do
      for occupancy in $matrix_occupancies; do
        for reuse in $matrix_reuses; do
          for topology in $matrix_topologies; do
            if ! applicable "$comparison" "$scale" "$occupancy" "$reuse"; then
              continue
            fi
            for side in $sides; do
              run_one "$comparison" "$side" "$scale" "$occupancy" "$reuse" "$topology"
              printf '%s\t%s\t%s\t%s\t%s\n' "$comparison" "$pair" "$position" "$side" "$row" >> "$raw_temporary"
            done
          done
        done
      done
    done
  done
}

pair=1
while [ "$pair" -le 15 ]; do
  if [ $((pair % 2)) -eq 1 ]; then
    run_matrix "$pair" AB "$comparisons_list" "$scales" "$occupancies" \
      "$reuses" "$topologies"
  else
    run_matrix "$pair" BA "$reverse_comparisons" "$reverse_scales" \
      "$reverse_occupancies" "$reverse_reuses" "$reverse_topologies"
  fi
  pair=$((pair + 1))
done

"$analyzer" "$raw_temporary" "$summary_temporary" \
  "$comparisons_temporary" "$assessment_temporary"
need_extension=0
if awk -F '\t' 'NR > 1 && $15 != "context" && $15 != "eligible" { bad = 1 }
                   END { exit bad ? 0 : 1 }' "$comparisons_temporary"; then
  need_extension=1
fi
if [ "$need_extension" -eq 1 ]; then
  while [ "$pair" -le 30 ]; do
    if [ $((pair % 2)) -eq 1 ]; then
      run_matrix "$pair" AB "$comparisons_list" "$scales" "$occupancies" \
        "$reuses" "$topologies"
    else
      run_matrix "$pair" BA "$reverse_comparisons" "$reverse_scales" \
        "$reverse_occupancies" "$reverse_reuses" "$reverse_topologies"
    fi
    pair=$((pair + 1))
  done
  "$analyzer" "$raw_temporary" "$summary_temporary" \
    "$comparisons_temporary" "$assessment_temporary"
fi
final_pairs=$((pair - 1))

if [ "$(source_bundle_hash)" != "$source_bundle" ] ||
   [ "$(sha256sum "$candidate" | awk '{print $1}')" != "$candidate_hash" ] ||
   [ "$(sha256sum "$frozen" | awk '{print $1}')" != "$guard_hash" ] ||
   [ "$(sha256sum "$rebuilt" | awk '{print $1}')" != "$guard_hash" ] ||
   [ "$(sha256sum "$analyzer" | awk '{print $1}')" != "$analyzer_hash" ] ||
   [ "$(sha256sum "$0" | awk '{print $1}')" != "$runner_hash" ]; then
  echo "source, binary, analyzer, runner, or guard changed during collection" >&2
  exit 1
fi
if [ -r "$cache" ] && [ "$(sha256sum "$cache" | awk '{print $1}')" != "$cache_hash" ]; then
  echo "CMake cache changed during collection" >&2
  exit 1
fi

mv "$raw_temporary" "$raw"
mv "$summary_temporary" "$summary"
mv "$comparisons_temporary" "$comparisons"
mv "$assessment_temporary" "$assessment"

campaign=$(awk -F '\t' '$1 == "campaign" { print $2; exit }' "$assessment")
compiler=$(awk -F= '$1 ~ /^CMAKE_CXX_COMPILER:/ { print $2; exit }' "$cache" 2>/dev/null || true)
if [ -z "$compiler" ]; then compiler=unknown; fi
model=$(sed -n 's/^model name[[:space:]]*:[[:space:]]*//p' /proc/cpuinfo | sed -n '1p')
governor=unknown
if [ -r "/sys/devices/system/cpu/cpu${cpu}/cpufreq/scaling_governor" ]; then
  governor=$(sed -n '1p' "/sys/devices/system/cpu/cpu${cpu}/cpufreq/scaling_governor")
fi

{
  printf 'field\tvalue\n'
  printf 'schema\tcdra-phase-recycle-manifest-v1\n'
  printf 'decision\t%s\n' "$campaign"
  printf 'source_head\t%s\n' "$source_head"
  printf 'source_status_sha256\t%s\n' "$source_status"
  printf 'baseline_head\t0a6e06e8fad41a6603ed2e0bf1351b09bfc7f373\n'
  printf 'guard_sha256\t%s\n' "$guard_hash"
  printf 'guard_identity\tpass\n'
  printf 'candidate_sha256\t%s\n' "$candidate_hash"
  printf 'layouts\t%s\n' "$("$candidate" --layouts)"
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
  printf 'comparison_groups\t80\n'
  printf 'decisive_comparisons\t40\n'
  printf 'noise_gate_percent\t5\n'
  printf 'reuse_values\t1,4,16\n'
  printf 'occupancies\thalf,high\n'
  printf 'rebuild_reuse1_ratio_gate\t1.25\n'
  printf 'rebuild_reuse4_ratio_gate\t0.75\n'
  printf 'rebuild_reuse4_savings_ns\t200\n'
  printf 'rebuild_reuse16_ratio_gate\t0.45\n'
  printf 'rebuild_reuse16_savings_ns\t1000\n'
  printf 'value_reuse16_ratio_gate\t0.60\n'
  printf 'value_reuse16_savings_ns\t1000\n'
  printf 'bump_reuse16_tax_ns_per_generation\t200\n'
  printf 'ordinary_ratio_gate\t1.05\n'
  printf 'ordinary_additive_gate_ns\t15\n'
  printf 'analyzer_sha256\t%s\n' "$analyzer_hash"
  printf 'runner_sha256\t%s\n' "$runner_hash"
  printf 'source_bundle_sha256\t%s\n' "$source_bundle"
  printf 'cmake_cache_sha256\t%s\n' "$cache_hash"
  printf 'raw_sha256\t%s\n' "$(sha256sum "$raw" | awk '{print $1}')"
  printf 'summary_sha256\t%s\n' "$(sha256sum "$summary" | awk '{print $1}')"
  printf 'comparisons_sha256\t%s\n' "$(sha256sum "$comparisons" | awk '{print $1}')"
  printf 'assessment_sha256\t%s\n' "$(sha256sum "$assessment" | awk '{print $1}')"
  for artifact in $provenance_files; do
    printf 'source:%s\t%s\n' "$artifact" \
      "$(sha256sum "$repo_root/$artifact" | awk '{print $1}')"
  done
} > "$manifest"

printf 'phase-recycle evidence wrote %s through %s (%s pairs; %s)\n' \
  "$raw" "$manifest" "$final_pairs" "$campaign"
