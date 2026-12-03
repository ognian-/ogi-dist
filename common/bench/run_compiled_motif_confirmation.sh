#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
analyzer=$script_dir/analyze_compiled_motif_confirmation.sh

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
if [ "$generations" != 524288 ]; then
  echo "GENERATIONS must be the frozen value 524288" >&2
  exit 2
fi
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
    echo "binary storage geometry mismatch: $binary" >&2
    exit 2
  fi
done
if [ "$("$frozen" --feature)" != 0 ] ||
   [ "$("$rebuilt" --feature)" != 0 ] ||
   [ "$("$candidate" --feature)" != 1 ]; then
  echo "compiled-motif confirmation feature identity mismatch" >&2
  exit 2
fi
guard_layout=$(printf '0\t0\t0\t0\t0\t0\t0\t0\t32\t24')
candidate_layout=$(printf '24\t24\t8\t16\t24\t24\t8\t16\t32\t24')
if [ "$("$frozen" --layouts)" != "$guard_layout" ] ||
   [ "$("$rebuilt" --layouts)" != "$guard_layout" ] ||
   [ "$("$candidate" --layouts)" != "$candidate_layout" ]; then
  echo "compiled-motif confirmation layout gate mismatch" >&2
  exit 2
fi
if [ ! -x "$analyzer" ]; then
  echo "compiled-motif confirmation analyzer is not executable" >&2
  exit 2
fi
if ! command -v taskset >/dev/null 2>&1; then
  echo "taskset is required for pinned measurements" >&2
  exit 2
fi

guard_hash=$(sha256sum "$frozen" | awk '{print $1}')
rebuilt_hash=$(sha256sum "$rebuilt" | awk '{print $1}')
if [ "$guard_hash" != "$rebuilt_hash" ]; then
  echo "macro-disabled compiled-motif confirmation guard binary drift" >&2
  exit 1
fi

raw=${output_stem}-raw.tsv
summary=${output_stem}-summary.tsv
comparisons=${output_stem}-comparisons.tsv
assessment=${output_stem}-assessment.tsv
manifest=${output_stem}-manifest.tsv
mkdir -p "$(dirname -- "$output_stem")"

provenance_files='common/experimental/include/ogi/experimental/compiled_motif_transaction.hpp
common/include/ogi/resource.hpp
common/include/ogi/memory.hpp
common/bench/bench_compiled_motif_confirmation.cpp
common/bench/compiled_recipe_transaction_control.hpp
common/bench/analyze_compiled_motif_confirmation.sh
common/bench/run_compiled_motif_confirmation.sh
common/test/test_compiled_motif_transaction.cpp
common/test/test_compiled_motif_confirmation_analyzer.sh
common/experimental/test/compiled_motif_transaction_strict.cpp
common/CMakeLists.txt
COMPILED-MOTIF-TRANSACTION-DESIGN.md
COMPILED-MOTIF-TRANSACTION-RESULTS.md
PLAN-COMPILED-MOTIF-MEASUREMENT-CONFIRMATION.md'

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

temporary_dir=$(mktemp -d "${TMPDIR:-/tmp}/ogi-compiled-motif-confirmation.XXXXXX")
trap 'rm -r -- "$temporary_dir"' EXIT HUP INT TERM

allowed=$(sed -n 's/^Cpus_allowed_list:[[:space:]]*//p' /proc/self/status)
if [ -n "${COMPILED_MOTIF_CONFIRMATION_CPU:-}" ]; then
  cpu=$COMPILED_MOTIF_CONFIRMATION_CPU
else
  cpu=$(printf '%s\n' "$allowed" | sed 's/[-,].*$//')
fi
case "$cpu" in
  *[!0-9]*|'') echo "invalid benchmark CPU: $cpu" >&2; exit 2 ;;
esac
if ! taskset -c "$cpu" true >/dev/null 2>&1; then
  echo "CPU $cpu is outside Cpus_allowed_list=$allowed" >&2
  exit 2
fi

frequency_root=/sys/devices/system/cpu/cpu$cpu/cpufreq
frequency_path=$frequency_root/scaling_cur_freq
governor=$(sed -n '1p' "$frequency_root/scaling_governor" 2>/dev/null || true)
driver=$(sed -n '1p' "$frequency_root/scaling_driver" 2>/dev/null || true)
energy_preference=$(sed -n '1p' "$frequency_root/energy_performance_preference" 2>/dev/null || true)

benchmark_header='schema\trecipe\toccupancy\treuse\tvariant\toperations\telapsed_ns\tsegment_count\tgroup_count\trepeat_blocks\tobject_count\tobject_bytes\trequired_bytes\tpadding_bytes\trequired_alignment\tcaller_bytes\tinner_generations\tbind_calls\tunbind_calls\trecycle_calls\ttyped_accesses\tmotif_iterations\ttransaction_calls\tclosure_calls\tstate_commits\ttyped_state_bytes\taccess_bytes\tgroup_view_bytes\tmotif_view_bytes\tborrowed_region_bytes\tbump_bytes\tconstructors\tcopy_moves\tdestructors\tstable_address_failures\tlive_value_failures\tguard_failures\tchecksum\ttimer_boundaries\tcpu_start\tcpu_end\tvoluntary_context_switches\tinvoluntary_context_switches\tcalibration_ticks\tcalibration_ns'

comparisons_list='motif_direct motif_bump motif_recipe motif_rebind isolation_manual_direct'
reverse_comparisons='isolation_manual_direct motif_rebind motif_recipe motif_bump motif_direct'
recipes='dense padded'
reverse_recipes='padded dense'
occupancies='half high'
reverse_occupancies='high half'
reuses='1 4 16'
reverse_reuses='16 4 1'

applicable() {
  case "$1" in
    motif_direct|motif_rebind) return 0 ;;
    motif_bump|motif_recipe) [ "$4" = 16 ] ;;
    isolation_manual_direct) [ "$3" = high ] && [ "$4" = 4 ] ;;
    *) return 1 ;;
  esac
}

select_command() {
  selected_comparison=$1 selected_side=$2
  selected_binary=$candidate
  case "$selected_comparison:$selected_side" in
    motif_direct:A|motif_bump:A|motif_recipe:A|motif_rebind:A)
      selected_variant=motif_retained ;;
    motif_direct:B) selected_variant=manual_direct ;;
    motif_bump:B) selected_variant=manual_bump ;;
    motif_recipe:B) selected_variant=recipe_retained ;;
    motif_rebind:B) selected_variant=motif_rebind ;;
    isolation_manual_direct:A) selected_variant=manual_direct ;;
    isolation_manual_direct:B)
      selected_binary=$frozen
      selected_variant=manual_direct ;;
    *) return 1 ;;
  esac
}

run_one() {
  run_comparison=$1 run_side=$2 run_recipe=$3 run_occupancy=$4 run_reuse=$5
  select_command "$run_comparison" "$run_side"
  frequency_before=$(sed -n '1p' "$frequency_path" 2>/dev/null || printf '0\n')
  output=$(LC_ALL=C taskset -c "$cpu" "$selected_binary" \
    "$selected_variant" "$run_recipe" "$run_occupancy" "$run_reuse" \
    "$generations") || {
    echo "benchmark failed: $run_comparison/$run_side/$run_recipe/$run_occupancy/$run_reuse" >&2
    exit 1
  }
  frequency_after=$(sed -n '1p' "$frequency_path" 2>/dev/null || printf '0\n')
  case "$frequency_before:$frequency_after" in
    *[!0-9:]*|:*|*:) frequency_before=0; frequency_after=0 ;;
  esac
  output_header=$(printf '%s\n' "$output" | sed -n '1p')
  row=$(printf '%s\n' "$output" | sed -n '2p')
  if [ "$output_header" != "$(printf '%b' "$benchmark_header")" ] ||
     [ -z "$row" ] ||
     [ "$(printf '%s\n' "$output" | wc -l | tr -d ' ')" -ne 2 ]; then
    echo "invalid benchmark output: $run_comparison/$run_side/$run_recipe/$run_occupancy/$run_reuse" >&2
    exit 1
  fi
}

warm_up_matrix() {
  for comparison in $comparisons_list; do
    for recipe in $recipes; do
      for occupancy in $occupancies; do
        for reuse in $reuses; do
          if applicable "$comparison" "$recipe" "$occupancy" "$reuse"; then
            run_one "$comparison" A "$recipe" "$occupancy" "$reuse"
            run_one "$comparison" B "$recipe" "$occupancy" "$reuse"
          fi
        done
      done
    done
  done
}

run_matrix() {
  round=$1 first_pair=$2 last_pair=$3 pair=$2
  while [ "$pair" -le "$last_pair" ]; do
    if [ $((pair % 2)) -eq 1 ]; then
      position=AB sides='A B' matrix_comparisons=$comparisons_list
      matrix_recipes=$recipes matrix_occupancies=$occupancies matrix_reuses=$reuses
    else
      position=BA sides='B A' matrix_comparisons=$reverse_comparisons
      matrix_recipes=$reverse_recipes matrix_occupancies=$reverse_occupancies
      matrix_reuses=$reverse_reuses
    fi
    for comparison in $matrix_comparisons; do
      for recipe in $matrix_recipes; do
        for occupancy in $matrix_occupancies; do
          for reuse in $matrix_reuses; do
            if applicable "$comparison" "$recipe" "$occupancy" "$reuse"; then
              for side in $sides; do
                run_one "$comparison" "$side" "$recipe" "$occupancy" "$reuse"
                printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
                  "$comparison" "$round" "$pair" "$position" "$side" "$cpu" \
                  "$frequency_before" "$frequency_after" "$row" >> "$raw_temporary"
              done
            fi
          done
        done
      done
    done
    pair=$((pair + 1))
  done
}

collect_attempt() {
  attempt=$1
  raw_temporary=$temporary_dir/attempt-$attempt-raw.tsv
  summary_temporary=$temporary_dir/attempt-$attempt-summary.tsv
  comparisons_temporary=$temporary_dir/attempt-$attempt-comparisons.tsv
  assessment_temporary=$temporary_dir/attempt-$attempt-assessment.tsv
  printf 'comparison\tround\tpair\tposition\tside\trequested_cpu\tfrequency_before_khz\tfrequency_after_khz\t%b\n' \
    "$benchmark_header" > "$raw_temporary"
  warm_up_matrix
  run_matrix 1 1 15
  warm_up_matrix
  run_matrix 2 16 30
  analysis_status=0
  "$analyzer" "$raw_temporary" "$summary_temporary" \
    "$comparisons_temporary" "$assessment_temporary" || analysis_status=$?
}

attempt_count=1
collect_attempt 1
if [ "$analysis_status" -eq 5 ]; then
  cp "$raw_temporary" "${output_stem}-attempt1-raw.tsv"
  cp "$summary_temporary" "${output_stem}-attempt1-summary.tsv"
  cp "$comparisons_temporary" "${output_stem}-attempt1-comparisons.tsv"
  cp "$assessment_temporary" "${output_stem}-attempt1-assessment.tsv"
  attempt_count=2
  collect_attempt 2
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
outlined_recipe_helpers=$(nm -C "$candidate" | awk '
  /construct_motif_recipe|construct_uncompressed_recipe|construct_uncompressed_group/ {++count}
  END {print count + 0}
')
motif_lifecycle_symbols=$(nm -C "$candidate" | awk '
  /motif_lifecycle</ {++count}
  END {print count + 0}
')
largest_motif_lifecycle=$(nm -S --size-sort -C "$candidate" | awk '
  function hex(value, result, index_value, digit) {
    result = 0
    value = tolower(value)
    for (index_value = 1; index_value <= length(value); ++index_value) {
      digit = index("0123456789abcdef", substr(value, index_value, 1)) - 1
      result = result * 16 + digit
    }
    return result
  }
  /motif_lifecycle</ {
    value = hex($2)
    if (value > maximum) maximum = value
  }
  END {print maximum + 0}
')
{
  printf 'metric\tvalue\n'
  printf 'source_head\t%s\n' "$source_head"
  printf 'source_bundle_sha256\t%s\n' "$source_bundle"
  printf 'caller_bytes\t%s\n' "$leaf_bytes"
  printf 'generations_per_observation\t%s\n' "$generations"
  printf 'pair_count\t30\n'
  printf 'round_count\t2\n'
  printf 'pairs_per_round\t15\n'
  printf 'warmups_per_command_per_round\t1\n'
  printf 'matrix_attempts\t%s\n' "$attempt_count"
  printf 'cpu\t%s\n' "$cpu"
  printf 'cpus_allowed_list\t%s\n' "$allowed"
  printf 'frequency_path\t%s\n' "$frequency_path"
  printf 'frequency_governor\t%s\n' "${governor:-unavailable}"
  printf 'frequency_driver\t%s\n' "${driver:-unavailable}"
  printf 'energy_performance_preference\t%s\n' "${energy_preference:-unavailable}"
  printf 'frozen_guard_sha256\t%s\n' "$guard_hash"
  printf 'rebuilt_guard_sha256\t%s\n' "$rebuilt_hash"
  printf 'candidate_sha256\t%s\n' "$candidate_hash"
  printf 'analyzer_sha256\t%s\n' "$analyzer_hash"
  printf 'runner_sha256\t%s\n' "$runner_hash"
  printf 'frozen_text_bytes\t%s\n' "$frozen_text"
  printf 'candidate_text_bytes\t%s\n' "$candidate_text"
  printf 'candidate_text_delta_bytes\t%s\n' "$text_delta"
  printf 'outlined_recipe_helpers\t%s\n' "$outlined_recipe_helpers"
  printf 'motif_lifecycle_symbols\t%s\n' "$motif_lifecycle_symbols"
  printf 'largest_motif_lifecycle_bytes\t%s\n' "$largest_motif_lifecycle"
  if [ "$attempt_count" -eq 2 ]; then
    printf 'attempt1_raw_sha256\t%s\n' \
      "$(sha256sum "${output_stem}-attempt1-raw.tsv" | awk '{print $1}')"
    printf 'attempt1_decision\t%s\n' \
      "$(awk -F '\t' '$1 == "decision" {print $2}' "${output_stem}-attempt1-assessment.tsv")"
  fi
  for artifact in $provenance_files; do
    printf 'source:%s\t%s\n' "$artifact" \
      "$(sha256sum "$repo_root/$artifact" | awk '{print $1}')"
  done
} > "$manifest"

if [ "$text_delta" -gt 131072 ]; then
  echo "candidate text-size delta exceeds 128 KiB" >&2
  exit 1
fi
if [ "$outlined_recipe_helpers" -ne 0 ]; then
  echo "caller recipe helpers were outlined" >&2
  exit 1
fi
if [ "$motif_lifecycle_symbols" -ne 8 ] || [ "$largest_motif_lifecycle" -gt 8192 ]; then
  echo "compiled motif lifecycle symbol/size gate failed" >&2
  exit 1
fi
if [ "$analysis_status" -ne 0 ]; then
  echo "compiled-motif confirmation gates failed; artifacts retained" >&2
  exit "$analysis_status"
fi
echo "compiled-motif confirmation retained by frozen gates: $output_stem"
