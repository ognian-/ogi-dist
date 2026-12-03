#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
analyzer=$script_dir/analyze_cdra_heterogeneous_phase.sh

if [ "$#" -ne 6 ]; then
  echo "usage: $0 FROZEN_GUARD CANDIDATE REBUILT_GUARD OUTPUT_STEM GENERATIONS LEAF_BYTES" >&2
  exit 2
fi

frozen=$1
candidate=$2
rebuilt=$3
output_stem=$4
generations=$5
leaf_bytes=$6
case "$generations" in
  *[!0-9]*|'') echo "GENERATIONS must be a positive integer" >&2; exit 2 ;;
  0) echo "GENERATIONS must be non-zero" >&2; exit 2 ;;
esac
case "$leaf_bytes" in
  4096|16384) ;;
  *) echo "LEAF_BYTES must be 4096 or 16384" >&2; exit 2 ;;
esac
if [ $((generations % 16)) -ne 0 ]; then
  echo "GENERATIONS must be divisible by 16" >&2
  exit 2
fi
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
  echo "heterogeneous-phase feature identity mismatch" >&2
  exit 2
fi
guard_layout=$(printf '224\t64\t0\t0\t24')
candidate_layout=$(printf '224\t64\t96\t16\t24')
if [ "$("$frozen" --layouts)" != "$guard_layout" ] ||
   [ "$("$rebuilt" --layouts)" != "$guard_layout" ] ||
   [ "$("$candidate" --layouts)" != "$candidate_layout" ]; then
  echo "heterogeneous-phase layout gate mismatch" >&2
  exit 2
fi
if [ ! -x "$analyzer" ]; then
  echo "heterogeneous-phase analyzer is not executable" >&2
  exit 2
fi
if ! command -v taskset >/dev/null 2>&1; then
  echo "taskset is required for pinned phase measurements" >&2
  exit 2
fi

guard_hash=$(sha256sum "$frozen" | awk '{print $1}')
rebuilt_hash=$(sha256sum "$rebuilt" | awk '{print $1}')
if [ "$guard_hash" != "$rebuilt_hash" ]; then
  echo "macro-disabled heterogeneous-phase guard binary drift" >&2
  exit 1
fi

raw=${output_stem}-raw.tsv
summary=${output_stem}-summary.tsv
comparisons=${output_stem}-comparisons.tsv
assessment=${output_stem}-assessment.tsv
manifest=${output_stem}-manifest.tsv
mkdir -p "$(dirname -- "$output_stem")"

provenance_files='common/experimental/include/ogi/experimental/cdra.hpp
common/experimental/include/ogi/experimental/cdra_heterogeneous_phase.hpp
common/include/ogi/memory.hpp
common/include/ogi/resource.hpp
common/bench/bench_cdra_topology.cpp
common/bench/bench_cdra_heterogeneous_phase.cpp
common/bench/analyze_cdra_heterogeneous_phase.sh
common/bench/run_cdra_heterogeneous_phase.sh
common/test/test_cdra_heterogeneous_phase.cpp
common/test/test_cdra_heterogeneous_phase_benchmark_analyzer.sh
common/experimental/test/cdra_heterogeneous_phase_strict.cpp
common/CMakeLists.txt
PLAN-CDRA-HETEROGENEOUS-PHASE.md'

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

if [ -n "$(git -C "$repo_root" status --short)" ]; then
  echo "primary benchmark requires a clean source tree" >&2
  exit 2
fi
source_head=$(git -C "$repo_root" rev-parse HEAD)
source_bundle=$(source_bundle_hash)
candidate_hash=$(sha256sum "$candidate" | awk '{print $1}')
analyzer_hash=$(sha256sum "$analyzer" | awk '{print $1}')
runner_hash=$(sha256sum "$0" | awk '{print $1}')

temporary_dir=$(mktemp -d "${TMPDIR:-/tmp}/ogi-cdra-heterogeneous.XXXXXX")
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

benchmark_header='schema\trecipe\toccupancy\treuse\tvariant\toperations\telapsed_ns\tgroup_count\tobject_count\tobject_bytes\tpayload_bytes\talignment_padding_bytes\trequired_alignment\treserved_leaves\tinner_cycles\tallocation_calls\trelease_calls\trecycle_calls\tpeak_reserved_bytes\tpeak_live_bytes\treserved_per_live_milli\tacquire_searches\tvisited_nodes\texact_claim_attempts\townership_validation_nodes\trelease_parent_nodes\tsplit_operations\tcoalesce_operations\tallocator_bytes\tregion_bytes\ttyped_state_bytes\tview_bytes\tbump_bytes\tconstructors\tcopy_moves\tdestructors\tstable_address_failures\tlive_value_failures\tglobal_mutation_failures\tfull_recovery\tchecksum\ttimer_boundaries'
printf 'comparison\tpair\tposition\tside\t%b\n' "$benchmark_header" > "$raw_temporary"

comparisons_list='phase_reenter phase_bump reenter_bump isolation_bump_reenter'
reverse_comparisons='isolation_bump_reenter reenter_bump phase_bump phase_reenter'
recipes='dense padded'
reverse_recipes='padded dense'
occupancies='half high'
reverse_occupancies='high half'
reuses='1 4 16'
reverse_reuses='16 4 1'
topologies='packed frontier'
reverse_topologies='frontier packed'

applicable() {
  case "$1" in
    phase_reenter|phase_bump|reenter_bump) return 0 ;;
    isolation_bump_reenter) [ "$3" = high ] && [ "$4" = 4 ] ;;
    *) return 1 ;;
  esac
}

select_command() {
  selected_comparison=$1
  selected_side=$2
  selected_topology=$3
  selected_binary=$candidate
  case "$selected_comparison:$selected_side" in
    phase_reenter:A|phase_bump:A) selected_variant=typed_phase_$selected_topology ;;
    phase_reenter:B) selected_variant=typed_reenter_$selected_topology ;;
    phase_bump:B) selected_variant=bump_phase_$selected_topology ;;
    reenter_bump:A) selected_variant=typed_reenter_$selected_topology ;;
    reenter_bump:B) selected_variant=bump_reenter_$selected_topology ;;
    isolation_bump_reenter:A) selected_variant=bump_reenter_$selected_topology ;;
    isolation_bump_reenter:B)
      selected_binary=$frozen
      selected_variant=bump_reenter_$selected_topology ;;
    *) return 1 ;;
  esac
}

run_one() {
  run_comparison=$1 run_side=$2 run_recipe=$3 run_occupancy=$4
  run_reuse=$5 run_topology=$6
  select_command "$run_comparison" "$run_side" "$run_topology"
  output=$(LC_ALL=C taskset -c "$cpu" "$selected_binary" \
    "$selected_variant" "$run_recipe" "$run_occupancy" "$run_reuse" \
    "$generations") || {
    echo "benchmark failed: $run_comparison/$run_side/$run_recipe/$run_occupancy/$run_reuse/$run_topology" >&2
    exit 1
  }
  output_header=$(printf '%s\n' "$output" | sed -n '1p')
  row=$(printf '%s\n' "$output" | sed -n '2p')
  if [ "$output_header" != "$(printf '%b' "$benchmark_header")" ] ||
     [ -z "$row" ] ||
     [ "$(printf '%s\n' "$output" | wc -l | tr -d ' ')" -ne 2 ]; then
    echo "invalid benchmark output: $run_comparison/$run_side/$run_recipe/$run_occupancy/$run_reuse/$run_topology" >&2
    exit 1
  fi
}

# Discard one independent-process warm-up for every command shape.
for comparison in $comparisons_list; do
  for recipe in $recipes; do
    for occupancy in $occupancies; do
      for reuse in $reuses; do
        for topology in $topologies; do
          if applicable "$comparison" "$recipe" "$occupancy" "$reuse"; then
            run_one "$comparison" A "$recipe" "$occupancy" "$reuse" "$topology"
            run_one "$comparison" B "$recipe" "$occupancy" "$reuse" "$topology"
          fi
        done
      done
    done
  done
done

run_matrix() {
  first_pair=$1 last_pair=$2
  pair=$first_pair
  while [ "$pair" -le "$last_pair" ]; do
    if [ $((pair % 2)) -eq 1 ]; then
      position=AB sides='A B' matrix_comparisons=$comparisons_list
      matrix_recipes=$recipes matrix_occupancies=$occupancies
      matrix_reuses=$reuses matrix_topologies=$topologies
    else
      position=BA sides='B A' matrix_comparisons=$reverse_comparisons
      matrix_recipes=$reverse_recipes matrix_occupancies=$reverse_occupancies
      matrix_reuses=$reverse_reuses matrix_topologies=$reverse_topologies
    fi
    for comparison in $matrix_comparisons; do
      for recipe in $matrix_recipes; do
        for occupancy in $matrix_occupancies; do
          for reuse in $matrix_reuses; do
            for topology in $matrix_topologies; do
              if applicable "$comparison" "$recipe" "$occupancy" "$reuse"; then
                for side in $sides; do
                  run_one "$comparison" "$side" "$recipe" "$occupancy" \
                    "$reuse" "$topology"
                  printf '%s\t%s\t%s\t%s\t%s\n' "$comparison" "$pair" \
                    "$position" "$side" "$row" >> "$raw_temporary"
                done
              fi
            done
          done
        done
      done
    done
    pair=$((pair + 1))
  done
}

run_matrix 1 15
analysis_status=0
"$analyzer" "$raw_temporary" "$summary_temporary" \
  "$comparisons_temporary" "$assessment_temporary" || analysis_status=$?

extend=0
if grep -q '[[:space:]]noisy$' "$comparisons_temporary"; then extend=1; fi
if awk -F '\t' '
  NR == 1 {next}
  $1 == "phase_reenter" && $4 == 1 && $10 >= 1.14 && $10 <= 1.26 {found=1}
  $1 == "phase_reenter" && $4 == 4 && $10 >= 0.855 && $10 <= 0.945 {found=1}
  $1 == "phase_reenter" && $4 == 16 && $10 >= 0.76 && $10 <= 0.84 {found=1}
  $1 == "phase_bump" && $4 == 16 && $10 >= 1.6625 && $10 <= 1.8375 {found=1}
  $1 == "phase_bump" && $4 == 16 && $12 >= 4.75 && $12 <= 5.25 {found=1}
  $1 == "isolation_bump_reenter" && $10 >= 0.9975 && $10 <= 1.1025 {found=1}
  END {exit found ? 0 : 1}
' "$comparisons_temporary"; then extend=1; fi

pair_count=15
if [ "$extend" -eq 1 ]; then
  run_matrix 16 30
  pair_count=30
  analysis_status=0
  "$analyzer" "$raw_temporary" "$summary_temporary" \
    "$comparisons_temporary" "$assessment_temporary" || analysis_status=$?
fi

cp "$raw_temporary" "$raw"
cp "$summary_temporary" "$summary"
cp "$comparisons_temporary" "$comparisons"
cp "$assessment_temporary" "$assessment"

text_size() {
  size -A "$1" | awk '$1 == ".text" {print $2; found=1} END {if (!found) print 0}'
}
frozen_text=$(text_size "$frozen")
candidate_text=$(text_size "$candidate")
text_delta=$((candidate_text - frozen_text))
{
  printf 'metric\tvalue\n'
  printf 'source_head\t%s\n' "$source_head"
  printf 'source_bundle_sha256\t%s\n' "$source_bundle"
  printf 'leaf_bytes\t%s\n' "$leaf_bytes"
  printf 'generations_per_observation\t%s\n' "$generations"
  printf 'pair_count\t%s\n' "$pair_count"
  printf 'cpu\t%s\n' "$cpu"
  printf 'frozen_guard_sha256\t%s\n' "$guard_hash"
  printf 'rebuilt_guard_sha256\t%s\n' "$rebuilt_hash"
  printf 'candidate_sha256\t%s\n' "$candidate_hash"
  printf 'analyzer_sha256\t%s\n' "$analyzer_hash"
  printf 'runner_sha256\t%s\n' "$runner_hash"
  printf 'frozen_text_bytes\t%s\n' "$frozen_text"
  printf 'candidate_text_bytes\t%s\n' "$candidate_text"
  printf 'candidate_text_delta_bytes\t%s\n' "$text_delta"
  for artifact in $provenance_files; do
    printf 'source:%s\t%s\n' "$artifact" \
      "$(sha256sum "$repo_root/$artifact" | awk '{print $1}')"
  done
} > "$manifest"

if [ "$text_delta" -gt 131072 ]; then
  echo "candidate text-size delta exceeds 128 KiB" >&2
  exit 1
fi
if [ "$analysis_status" -ne 0 ]; then
  echo "heterogeneous-phase retain gates failed; artifacts retained" >&2
  exit "$analysis_status"
fi
echo "heterogeneous-phase benchmark retained by frozen gates: $output_stem"
