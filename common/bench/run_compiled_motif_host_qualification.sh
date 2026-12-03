#!/bin/sh
set -eu

if [ "$#" -ne 9 ]; then
  echo "usage: $0 FROZEN_4K REBUILT_4K FROZEN_16K REBUILT_16K INVENTORY_MANIFEST SCREEN_MANIFEST OUTPUT_STEM CPU OCCASION" >&2
  exit 2
fi

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
analyzer=$script_dir/analyze_compiled_motif_host_qualification.sh
frozen4=$1
rebuilt4=$2
frozen16=$3
rebuilt16=$4
inventory_manifest=$5
screen_manifest=$6
output_stem=$7
cpu=$8
occasion=$9
generations=524288
expected_hash4=895e91dc15d2b1069ada5e86ab84baa05fe5f862ee16ab5df5f938973c6a60a9
expected_hash16=ab4d7a524090d0c6566feaf4e06c65cc9caaa34c61f42f53e4b646df2aca968d

case "$cpu:$occasion" in
  *[!0-9:]*|:*|*:) echo "CPU and OCCASION must be integers" >&2; exit 2 ;;
esac
case "$occasion" in 1|2) ;; *) echo "OCCASION must be 1 or 2" >&2; exit 2 ;; esac
if [ ! -x "$analyzer" ] || ! command -v taskset >/dev/null 2>&1; then
  echo "host qualification requires executable analyzer and taskset" >&2
  exit 2
fi
for artifact in "$inventory_manifest" "$screen_manifest"; do
  if [ ! -f "$artifact" ]; then
    echo "missing host-qualification prerequisite: $artifact" >&2
    exit 2
  fi
done
if [ "$(awk -F '\t' '$1 == "schema" {print $2}' "$inventory_manifest")" != \
       compiled-motif-host-inventory-v1 ]; then
  echo "host inventory schema mismatch" >&2
  exit 2
fi
if [ "$(awk -F '\t' '$1 == "schema" {print $2}' "$screen_manifest")" != \
       compiled-motif-host-screen-manifest-v1 ] || \
   [ "$(awk -F '\t' '$1 == "decision" {print $2}' "$screen_manifest")" != qualify ] || \
   [ "$(awk -F '\t' '$1 == "selected_cpu" {print $2}' "$screen_manifest")" != "$cpu" ]; then
  echo "host screen did not qualify the requested CPU" >&2
  exit 2
fi
if ! taskset -c "$cpu" true >/dev/null 2>&1; then
  echo "CPU $cpu is not currently available to this process" >&2
  exit 2
fi
if [ -e "$repo_root/common/experimental/include/ogi/experimental/compiled_motif_transaction.hpp" ]; then
  echo "candidate header must remain absent during host qualification" >&2
  exit 2
fi
if [ -n "$(git -C "$repo_root" status --short)" ]; then
  echo "primary host qualification requires a clean source tree" >&2
  exit 2
fi

resolve_executable() {
  resolved_dir=$(CDPATH= cd -- "$(dirname -- "$1")" && pwd)
  printf '%s/%s\n' "$resolved_dir" "$(basename -- "$1")"
}

frozen4_path=$(resolve_executable "$frozen4")
rebuilt4_path=$(resolve_executable "$rebuilt4")
frozen16_path=$(resolve_executable "$frozen16")
rebuilt16_path=$(resolve_executable "$rebuilt16")
if [ "$frozen4_path" = "$rebuilt4_path" ] || \
   [ "$frozen16_path" = "$rebuilt16_path" ]; then
  echo "frozen and rebuilt guards must be distinct executable paths" >&2
  exit 2
fi

guard_layout=$(printf '0\t0\t0\t0\t0\t0\t0\t0\t32\t24')
check_guard() {
  binary=$1
  leaf_bytes=$2
  expected_hash=$3
  if [ ! -x "$binary" ] || [ "$(sha256sum "$binary" | awk '{print $1}')" != "$expected_hash" ] || \
     [ "$("$binary" --feature)" != 0 ] || \
     [ "$("$binary" --leaf-bytes)" != "$leaf_bytes" ] || \
     [ "$("$binary" --layouts)" != "$guard_layout" ]; then
    echo "macro-disabled guard identity mismatch: $binary" >&2
    exit 2
  fi
}
check_guard "$frozen4" 4096 "$expected_hash4"
check_guard "$rebuilt4" 4096 "$expected_hash4"
check_guard "$frozen16" 16384 "$expected_hash16"
check_guard "$rebuilt16" 16384 "$expected_hash16"

provenance_files='common/bench/bench_compiled_motif_confirmation.cpp
common/bench/analyze_compiled_motif_host_screen.sh
common/bench/screen_compiled_motif_host.sh
common/bench/analyze_compiled_motif_host_qualification.sh
common/bench/analyze_compiled_motif_host_occasions.sh
common/bench/run_compiled_motif_host_qualification.sh
common/bench/inspect_compiled_motif_host.sh
common/test/test_compiled_motif_host_qualification_analyzer.sh
common/CMakeLists.txt
PLAN-COMPILED-MOTIF-HOST-QUALIFICATION.md'

source_bundle_hash() {
  for artifact in $provenance_files; do
    if [ ! -f "$repo_root/$artifact" ]; then
      echo "missing host-qualification source: $artifact" >&2
      return 1
    fi
  done
  for artifact in $provenance_files; do
    sha256sum "$repo_root/$artifact"
  done | sha256sum | awk '{print $1}'
}

source_head=$(git -C "$repo_root" rev-parse HEAD)
source_bundle=$(source_bundle_hash)
if [ "$(awk -F '\t' '$1 == "source_bundle_sha256" {print $2}' "$screen_manifest")" != \
       "$source_bundle" ]; then
  echo "host-qualification source bundle drifted after CPU screening" >&2
  exit 2
fi

raw=${output_stem}-raw.tsv
summary=${output_stem}-summary.tsv
comparisons=${output_stem}-comparisons.tsv
assessment=${output_stem}-assessment.tsv
manifest=${output_stem}-manifest.tsv
mkdir -p "$(dirname -- "$output_stem")"

temporary_dir=$(mktemp -d "${TMPDIR:-/tmp}/ogi-compiled-motif-host-qualification.XXXXXX")
trap 'rm -r -- "$temporary_dir"' EXIT HUP INT TERM

benchmark_header='schema\trecipe\toccupancy\treuse\tvariant\toperations\telapsed_ns\tsegment_count\tgroup_count\trepeat_blocks\tobject_count\tobject_bytes\trequired_bytes\tpadding_bytes\trequired_alignment\tcaller_bytes\tinner_generations\tbind_calls\tunbind_calls\trecycle_calls\ttyped_accesses\tmotif_iterations\ttransaction_calls\tclosure_calls\tstate_commits\ttyped_state_bytes\taccess_bytes\tgroup_view_bytes\tmotif_view_bytes\tborrowed_region_bytes\tbump_bytes\tconstructors\tcopy_moves\tdestructors\tstable_address_failures\tlive_value_failures\tguard_failures\tchecksum\ttimer_boundaries\tcpu_start\tcpu_end\tvoluntary_context_switches\tinvoluntary_context_switches\tcalibration_ticks\tcalibration_ns'

select_binary() {
  selected_geometry=$1
  selected_side=$2
  case "$selected_geometry:$selected_side" in
    4096:A) selected_binary=$rebuilt4 ;;
    4096:B) selected_binary=$frozen4 ;;
    16384:A) selected_binary=$rebuilt16 ;;
    16384:B) selected_binary=$frozen16 ;;
    *) return 1 ;;
  esac
}

run_one() {
  run_geometry=$1
  run_side=$2
  run_recipe=$3
  select_binary "$run_geometry" "$run_side"
  frequency_path=/sys/devices/system/cpu/cpu$cpu/cpufreq/scaling_cur_freq
  frequency_before=$(sed -n '1p' "$frequency_path" 2>/dev/null || printf '0\n')
  output=$(LC_ALL=C taskset -c "$cpu" "$selected_binary" \
    manual_direct "$run_recipe" high 4 "$generations") || {
    echo "host-qualification benchmark failed: $run_geometry/$run_recipe/$run_side" >&2
    exit 1
  }
  frequency_after=$(sed -n '1p' "$frequency_path" 2>/dev/null || printf '0\n')
  case "$frequency_before:$frequency_after" in
    *[!0-9:]*|:*|*:) frequency_before=0; frequency_after=0 ;;
  esac
  output_header=$(printf '%s\n' "$output" | sed -n '1p')
  row=$(printf '%s\n' "$output" | sed -n '2p')
  if [ "$output_header" != "$(printf '%b' "$benchmark_header")" ] || \
     [ -z "$row" ] || \
     [ "$(printf '%s\n' "$output" | wc -l | tr -d ' ')" -ne 2 ]; then
    echo "invalid host-qualification output: $run_geometry/$run_recipe/$run_side" >&2
    exit 1
  fi
}

warm_up_matrix() {
  for geometry in 4096 16384; do
    for recipe in dense padded; do
      for side in A B; do
        run_one "$geometry" "$side" "$recipe"
      done
    done
  done
}

run_matrix() {
  round=$1
  pair=$2
  last_pair=$3
  while [ "$pair" -le "$last_pair" ]; do
    if [ $((pair % 2)) -eq 1 ]; then
      position=AB
      sides='A B'
      geometries='4096 16384'
      recipes='dense padded'
    else
      position=BA
      sides='B A'
      geometries='16384 4096'
      recipes='padded dense'
    fi
    for geometry in $geometries; do
      for recipe in $recipes; do
        for side in $sides; do
          run_one "$geometry" "$side" "$recipe"
          printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
            "$occasion" "$geometry" "$round" "$pair" "$position" "$side" \
            "$cpu" "$frequency_before" "$frequency_after" "$row" >> "$raw_temporary"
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
  printf 'occasion\tgeometry\tround\tpair\tposition\tside\trequested_cpu\tfrequency_before_khz\tfrequency_after_khz\t%b\n' \
    "$benchmark_header" > "$raw_temporary"
  warm_up_matrix
  run_matrix 1 1 15
  warm_up_matrix
  run_matrix 2 16 30
  analysis_status=0
  "$analyzer" "$raw_temporary" "$summary_temporary" \
    "$comparisons_temporary" "$assessment_temporary" "$occasion" || \
    analysis_status=$?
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

frequency_root=/sys/devices/system/cpu/cpu$cpu/cpufreq
{
  printf 'metric\tvalue\n'
  printf 'schema\tcompiled-motif-host-qualification-manifest-v1\n'
  printf 'occasion\t%s\n' "$occasion"
  printf 'source_head\t%s\n' "$source_head"
  printf 'source_bundle_sha256\t%s\n' "$source_bundle"
  printf 'cpu\t%s\n' "$cpu"
  printf 'cpus_allowed_list\t%s\n' "$(sed -n 's/^Cpus_allowed_list:[[:space:]]*//p' /proc/self/status)"
  printf 'boot_id\t%s\n' "$(sed -n '1p' /proc/sys/kernel/random/boot_id)"
  printf 'inventory_manifest_sha256\t%s\n' "$(sha256sum "$inventory_manifest" | awk '{print $1}')"
  printf 'screen_manifest_sha256\t%s\n' "$(sha256sum "$screen_manifest" | awk '{print $1}')"
  printf 'generations_per_observation\t%s\n' "$generations"
  printf 'pair_count\t30\n'
  printf 'round_count\t2\n'
  printf 'pairs_per_round\t15\n'
  printf 'warmups_per_command_per_round\t1\n'
  printf 'matrix_attempts\t%s\n' "$attempt_count"
  printf 'frequency_driver\t%s\n' "$(sed -n '1p' "$frequency_root/scaling_driver" 2>/dev/null || printf 'unavailable\n')"
  printf 'frequency_governor\t%s\n' "$(sed -n '1p' "$frequency_root/scaling_governor" 2>/dev/null || printf 'unavailable\n')"
  printf 'energy_performance_preference\t%s\n' "$(sed -n '1p' "$frequency_root/energy_performance_preference" 2>/dev/null || printf 'unavailable\n')"
  printf 'frozen_4k_sha256\t%s\n' "$expected_hash4"
  printf 'rebuilt_4k_sha256\t%s\n' "$expected_hash4"
  printf 'frozen_16k_sha256\t%s\n' "$expected_hash16"
  printf 'rebuilt_16k_sha256\t%s\n' "$expected_hash16"
  printf 'analyzer_sha256\t%s\n' "$(sha256sum "$analyzer" | awk '{print $1}')"
  printf 'runner_sha256\t%s\n' "$(sha256sum "$0" | awk '{print $1}')"
  printf 'raw_sha256\t%s\n' "$(sha256sum "$raw" | awk '{print $1}')"
  printf 'summary_sha256\t%s\n' "$(sha256sum "$summary" | awk '{print $1}')"
  printf 'comparisons_sha256\t%s\n' "$(sha256sum "$comparisons" | awk '{print $1}')"
  printf 'assessment_sha256\t%s\n' "$(sha256sum "$assessment" | awk '{print $1}')"
  printf 'decision\t%s\n' "$(awk -F '\t' '$1 == "decision" {print $2}' "$assessment")"
  printf 'candidate_header_absent\tyes\n'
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

if [ "$analysis_status" -ne 0 ]; then
  echo "compiled-motif host qualification occasion $occasion stopped; artifacts retained" >&2
  exit "$analysis_status"
fi
echo "compiled-motif host qualification occasion $occasion qualified"
