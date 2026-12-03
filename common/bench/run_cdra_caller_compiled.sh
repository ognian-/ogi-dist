#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
analyzer=$script_dir/analyze_cdra_caller_compiled.sh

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
  echo "caller-compiled feature identity mismatch" >&2
  exit 2
fi
if [ "$("$frozen" --layouts)" != "224	216	0	40" ] ||
   [ "$("$rebuilt" --layouts)" != "224	216	0	40" ] ||
   [ "$("$candidate" --layouts)" != "224	216	64	40" ]; then
  echo "caller-compiled layout gate mismatch" >&2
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

guard_hash=$(sha256sum "$frozen" | awk '{print $1}')
rebuilt_hash=$(sha256sum "$rebuilt" | awk '{print $1}')
if [ "$guard_hash" != "$rebuilt_hash" ]; then
  echo "macro-disabled guard binary drift" >&2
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
common/experimental/test/cdra_strict_compile.cpp
common/bench/bench_cdra_caller_compiled.cpp
common/bench/analyze_cdra_caller_compiled.sh
common/bench/run_cdra_caller_compiled.sh
common/test/test_cdra_caller_compiled.cpp
common/test/test_cdra_caller_compiled_benchmark_analyzer.sh
common/CMakeLists.txt
PLAN-CDRA-CALLER-COMPILED.md'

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

temporary_dir=$(mktemp -d "${TMPDIR:-/tmp}/ogi-cdra-compiled.XXXXXX")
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

benchmark_header='schema\tworkload\tscale\tvariant\toperations\telapsed_ns\tleaf_count\tsegment_count\tcompile_calls\treplay_calls\tdynamic_calls\treject_calls\tplan_attempts\tenvelope_visited_nodes\tfallback_visited_nodes\tclaim_preflight_nodes\tclaim_commit_nodes\townership_validation_nodes\trelease_parent_nodes\tsplit_operations\tcoalesce_operations\tprogram_bytes\tlease_bytes\tallocator_bytes\tbuilder_bytes\toperation_constructors\toperation_copy_moves\toperation_destructors\tstable_address_failures\tlive_value_failures\trejection_mutations\tfull_recovery\tchecksum\ttimer_boundaries'
printf 'comparison\tpair\tposition\tside\t%b\n' "$benchmark_header" > "$raw_temporary"

comparisons_list='hot_compiled_dynamic exact_compiled_exact first_compiled_dynamic builder_compiled_dynamic reject_compiled_dynamic isolation_dynamic isolation_exact isolation_builder isolation_region context_chain'
reverse_comparisons='context_chain isolation_region isolation_builder isolation_exact isolation_dynamic reject_compiled_dynamic builder_compiled_dynamic first_compiled_dynamic exact_compiled_exact hot_compiled_dynamic'
scales='cache standard'
reverse_scales='standard cache'
topologies='packed frontier'
reverse_topologies='frontier packed'

select_command() {
  selected_comparison=$1
  selected_side=$2
  selected_topology=$3
  selected_binary=$candidate
  case "$selected_comparison:$selected_side" in
    hot_compiled_dynamic:A|exact_compiled_exact:A|context_chain:A)
      selected_variant=compiled_$selected_topology ;;
    hot_compiled_dynamic:B|first_compiled_dynamic:B)
      selected_variant=dynamic_$selected_topology ;;
    exact_compiled_exact:B)
      selected_variant=exact_$selected_topology ;;
    first_compiled_dynamic:A)
      selected_variant=first_$selected_topology ;;
    builder_compiled_dynamic:A)
      selected_variant=builder_compiled_$selected_topology ;;
    builder_compiled_dynamic:B)
      selected_variant=builder_dynamic_$selected_topology ;;
    reject_compiled_dynamic:A)
      selected_variant=reject_compiled_$selected_topology ;;
    reject_compiled_dynamic:B)
      selected_variant=reject_dynamic_$selected_topology ;;
    isolation_dynamic:A)
      selected_variant=dynamic_$selected_topology ;;
    isolation_dynamic:B)
      selected_binary=$frozen; selected_variant=dynamic_$selected_topology ;;
    isolation_exact:A)
      selected_variant=exact_$selected_topology ;;
    isolation_exact:B)
      selected_binary=$frozen; selected_variant=exact_$selected_topology ;;
    isolation_builder:A)
      selected_variant=builder_dynamic_$selected_topology ;;
    isolation_builder:B)
      selected_binary=$frozen; selected_variant=builder_dynamic_$selected_topology ;;
    isolation_region:A)
      selected_variant=region_$selected_topology ;;
    isolation_region:B)
      selected_binary=$frozen; selected_variant=region_$selected_topology ;;
    context_chain:B)
      selected_variant=chain_$selected_topology ;;
    *) return 1 ;;
  esac
}

run_one() {
  run_comparison=$1
  run_side=$2
  run_scale=$3
  run_topology=$4
  select_command "$run_comparison" "$run_side" "$run_topology"
  output=$(LC_ALL=C taskset -c "$cpu" "$selected_binary" \
    "$selected_variant" "$run_scale" "$iterations") || {
    echo "benchmark failed: comparison=$run_comparison side=$run_side scale=$run_scale topology=$run_topology" >&2
    exit 1
  }
  header=$(printf '%s\n' "$output" | sed -n '1p')
  row=$(printf '%s\n' "$output" | sed -n '2p')
  if [ "$header" != "$(printf '%b' "$benchmark_header")" ] ||
     [ -z "$row" ] ||
     [ "$(printf '%s\n' "$output" | wc -l | tr -d ' ')" -ne 2 ]; then
    echo "invalid benchmark output: $run_comparison/$run_side/$run_scale/$run_topology" >&2
    exit 1
  fi
}

# One independent-process warm-up for every command shape.
for comparison in $comparisons_list; do
  for scale in $scales; do
    for topology in $topologies; do
      run_one "$comparison" A "$scale" "$topology"
      run_one "$comparison" B "$scale" "$topology"
    done
  done
done

run_matrix() {
  pair=$1
  position=$2
  matrix_comparisons=$3
  matrix_scales=$4
  matrix_topologies=$5
  if [ "$position" = AB ]; then sides='A B'; else sides='B A'; fi
  for comparison in $matrix_comparisons; do
    for scale in $matrix_scales; do
      for topology in $matrix_topologies; do
        for side in $sides; do
          run_one "$comparison" "$side" "$scale" "$topology"
          printf '%s\t%s\t%s\t%s\t%s\n' "$comparison" "$pair" \
            "$position" "$side" "$row" >> "$raw_temporary"
        done
      done
    done
  done
}

pair=1
while [ "$pair" -le 15 ]; do
  if [ $((pair % 2)) -eq 1 ]; then
    run_matrix "$pair" AB "$comparisons_list" "$scales" "$topologies"
  else
    run_matrix "$pair" BA "$reverse_comparisons" "$reverse_scales" \
      "$reverse_topologies"
  fi
  pair=$((pair + 1))
done

if ! "$analyzer" "$raw_temporary" "$summary_temporary" \
    "$comparisons_temporary" "$assessment_temporary"; then
  cp "$raw_temporary" "${output_stem}-rejected-raw.tsv"
  cp "$summary_temporary" "${output_stem}-rejected-summary.tsv"
  cp "$comparisons_temporary" "${output_stem}-rejected-comparisons.tsv"
  cp "$assessment_temporary" "${output_stem}-rejected-assessment.tsv"
  echo "analyzer rejected initial matrix; diagnostic evidence retained" >&2
  exit 1
fi

need_extension=$(awk -F '\t' 'NR > 1 && $11 + 0 > 3 { needed = 1 } END { print needed ? 1 : 0 }' "$summary_temporary")
near_gate=$(awk -F '\t' '
  NR == 1 || $12 == "context" { next }
  $1 == "hot_compiled_dynamic" && $8 > 0.776 && $8 < 0.824 { near = 1 }
  $1 == "exact_compiled_exact" && $8 > 0.7275 && $8 < 0.7725 { near = 1 }
  $1 == "first_compiled_dynamic" && $8 > 1.2125 && $8 < 1.2875 { near = 1 }
  $1 == "builder_compiled_dynamic" && $8 > 0.8245 && $8 < 0.8755 { near = 1 }
  $1 ~ /^isolation_/ && $8 > 1.0185 && $8 < 1.0815 { near = 1 }
  END { print near ? 1 : 0 }
' "$comparisons_temporary")
if [ "$near_gate" -eq 1 ]; then need_extension=1; fi

final_pairs=15
if [ "$need_extension" -eq 1 ]; then
  pair=16
  while [ "$pair" -le 30 ]; do
    if [ $((pair % 2)) -eq 1 ]; then
      run_matrix "$pair" AB "$comparisons_list" "$scales" "$topologies"
    else
      run_matrix "$pair" BA "$reverse_comparisons" "$reverse_scales" \
        "$reverse_topologies"
    fi
    pair=$((pair + 1))
  done
  final_pairs=30
  "$analyzer" "$raw_temporary" "$summary_temporary" \
    "$comparisons_temporary" "$assessment_temporary"
fi

if [ "$(source_bundle_hash)" != "$source_bundle" ] ||
   [ "$(git -C "$repo_root" rev-parse HEAD)" != "$source_head" ] ||
   [ "$(git -C "$repo_root" status --short | sha256sum | awk '{print $1}')" != "$source_status" ] ||
   [ "$(sha256sum "$frozen" | awk '{print $1}')" != "$guard_hash" ] ||
   [ "$(sha256sum "$rebuilt" | awk '{print $1}')" != "$guard_hash" ] ||
   [ "$(sha256sum "$candidate" | awk '{print $1}')" != "$candidate_hash" ] ||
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
  printf 'schema\tcdra-caller-compiled-manifest-v1\n'
  printf 'decision\t%s\n' "$campaign"
  printf 'source_head\t%s\n' "$source_head"
  printf 'source_status_sha256\t%s\n' "$source_status"
  printf 'baseline_head\t0bfda7b3fad9c65153b27a0e7e5789e820f57922\n'
  printf 'baseline_cdra_header_sha256\tab3e64da56d0909c0c424e17aceb29e379bcba018fa54d0b2949a7a0bc45c538\n'
  printf 'baseline_builder_header_sha256\t0aedbe8af682cf528b22931f8d1cefd573f580769b86072f90a4b686f163e172\n'
  printf 'guard_sha256\t%s\n' "$guard_hash"
  printf 'guard_identity\tpass\n'
  printf 'candidate_sha256\t%s\n' "$candidate_hash"
  printf 'candidate_layouts\t%s\n' "$("$candidate" --layouts)"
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
  printf 'hot_ratio_gate\t0.80\n'
  printf 'hot_savings_gate_ns\t30\n'
  printf 'exact_ratio_gate\t0.75\n'
  printf 'exact_savings_gate_ns\t40\n'
  printf 'builder_ratio_gate\t0.85\n'
  printf 'builder_savings_gate_ns\t75\n'
  printf 'first_ratio_gate\t1.25\n'
  printf 'ordinary_ratio_gate\t1.05\n'
  printf 'ordinary_additive_gate_ns\t10\n'
  printf 'reject_additive_gate_ns\t30\n'
  printf 'decisive_mad_gate_percent\t3\n'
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

printf 'caller-compiled evidence wrote %s through %s (%s pairs; %s)\n' \
  "$raw" "$manifest" "$final_pairs" "$campaign"
