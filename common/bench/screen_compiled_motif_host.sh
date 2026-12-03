#!/bin/sh
set -eu

if [ "$#" -ne 3 ]; then
  echo "usage: $0 GUARD_4K OUTPUT_STEM GENERATIONS" >&2
  exit 2
fi

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
analyzer=$script_dir/analyze_compiled_motif_host_screen.sh
guard=$1
output_stem=$2
generations=$3
expected_guard_hash=895e91dc15d2b1069ada5e86ab84baa05fe5f862ee16ab5df5f938973c6a60a9

if [ "$generations" != 524288 ]; then
  echo "GENERATIONS must be the frozen value 524288" >&2
  exit 2
fi
if [ ! -x "$guard" ] || [ ! -x "$analyzer" ]; then
  echo "host screen requires executable guard and analyzer" >&2
  exit 2
fi
if ! command -v taskset >/dev/null 2>&1; then
  echo "taskset is required for pinned screening" >&2
  exit 2
fi
if [ "$(sha256sum "$guard" | awk '{print $1}')" != "$expected_guard_hash" ] || \
   [ "$("$guard" --feature)" != 0 ] || \
   [ "$("$guard" --leaf-bytes)" != 4096 ] || \
   [ "$("$guard" --layouts)" != "$(printf '0\t0\t0\t0\t0\t0\t0\t0\t32\t24')" ]; then
  echo "4 KiB host-screen guard identity mismatch" >&2
  exit 2
fi
if [ -e "$repo_root/common/experimental/include/ogi/experimental/compiled_motif_transaction.hpp" ]; then
  echo "candidate header must remain absent during host qualification" >&2
  exit 2
fi
if [ -n "$(git -C "$repo_root" status --short)" ]; then
  echo "host screen requires a clean source tree" >&2
  exit 2
fi

cpus=$(
  for cpu_path in /sys/devices/system/cpu/cpu[0-9]*; do
    [ -d "$cpu_path" ] || continue
    cpu=${cpu_path##*cpu}
    case "$cpu" in *[!0-9]*|'') continue ;; esac
    online=1
    if [ -e "$cpu_path/online" ]; then
      online=$(sed -n '1p' "$cpu_path/online" 2>/dev/null || printf '0\n')
    fi
    if [ "$online" = 1 ] && taskset -c "$cpu" true >/dev/null 2>&1; then
      printf '%s\n' "$cpu"
    fi
  done | sort -n
)
cpu_count=$(printf '%s\n' "$cpus" | awk 'NF {++count} END {print count + 0}')
if [ "$cpu_count" -eq 0 ]; then
  echo "no online allowed CPU is available for host screening" >&2
  exit 2
fi

raw=${output_stem}-raw.tsv
summary=${output_stem}-summary.tsv
assessment=${output_stem}-assessment.tsv
manifest=${output_stem}-manifest.tsv
mkdir -p "$(dirname -- "$output_stem")"

temporary_dir=$(mktemp -d "${TMPDIR:-/tmp}/ogi-compiled-motif-host-screen.XXXXXX")
trap 'rm -r -- "$temporary_dir"' EXIT HUP INT TERM
raw_temporary=$temporary_dir/raw.tsv
summary_temporary=$temporary_dir/summary.tsv
assessment_temporary=$temporary_dir/assessment.tsv

benchmark_header='schema\trecipe\toccupancy\treuse\tvariant\toperations\telapsed_ns\tsegment_count\tgroup_count\trepeat_blocks\tobject_count\tobject_bytes\trequired_bytes\tpadding_bytes\trequired_alignment\tcaller_bytes\tinner_generations\tbind_calls\tunbind_calls\trecycle_calls\ttyped_accesses\tmotif_iterations\ttransaction_calls\tclosure_calls\tstate_commits\ttyped_state_bytes\taccess_bytes\tgroup_view_bytes\tmotif_view_bytes\tborrowed_region_bytes\tbump_bytes\tconstructors\tcopy_moves\tdestructors\tstable_address_failures\tlive_value_failures\tguard_failures\tchecksum\ttimer_boundaries\tcpu_start\tcpu_end\tvoluntary_context_switches\tinvoluntary_context_switches\tcalibration_ticks\tcalibration_ns'
printf 'cpu\tsample\tfrequency_before_khz\tfrequency_after_khz\t%b\n' \
  "$benchmark_header" > "$raw_temporary"

run_one() {
  run_cpu=$1
  frequency_path=/sys/devices/system/cpu/cpu$run_cpu/cpufreq/scaling_cur_freq
  frequency_before=$(sed -n '1p' "$frequency_path" 2>/dev/null || printf '0\n')
  output=$(LC_ALL=C taskset -c "$run_cpu" "$guard" \
    manual_direct padded high 4 "$generations") || {
    echo "host-screen benchmark failed on CPU $run_cpu" >&2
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
    echo "invalid host-screen benchmark output on CPU $run_cpu" >&2
    exit 1
  fi
}

for cpu in $cpus; do
  run_one "$cpu"
  sample=1
  while [ "$sample" -le 12 ]; do
    run_one "$cpu"
    printf '%s\t%s\t%s\t%s\t%s\n' "$cpu" "$sample" \
      "$frequency_before" "$frequency_after" "$row" >> "$raw_temporary"
    sample=$((sample + 1))
  done
done

analysis_status=0
"$analyzer" "$raw_temporary" "$summary_temporary" \
  "$assessment_temporary" "$cpu_count" || analysis_status=$?
cp "$raw_temporary" "$raw"
cp "$summary_temporary" "$summary"
cp "$assessment_temporary" "$assessment"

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

{
  printf 'metric\tvalue\n'
  printf 'schema\tcompiled-motif-host-screen-manifest-v1\n'
  printf 'source_head\t%s\n' "$(git -C "$repo_root" rev-parse HEAD)"
  printf 'source_bundle_sha256\t%s\n' "$(source_bundle_hash)"
  printf 'guard_sha256\t%s\n' "$expected_guard_hash"
  printf 'analyzer_sha256\t%s\n' "$(sha256sum "$analyzer" | awk '{print $1}')"
  printf 'runner_sha256\t%s\n' "$(sha256sum "$0" | awk '{print $1}')"
  printf 'generations_per_observation\t%s\n' "$generations"
  printf 'warmups_per_cpu\t1\n'
  printf 'samples_per_cpu\t12\n'
  printf 'cpu_count\t%s\n' "$cpu_count"
  printf 'cpus\t%s\n' "$(printf '%s\n' "$cpus" | paste -sd, -)"
  printf 'selected_cpu\t%s\n' "$(awk -F '\t' '$1 == "selected_cpu" {print $2}' "$assessment")"
  printf 'decision\t%s\n' "$(awk -F '\t' '$1 == "decision" {print $2}' "$assessment")"
  printf 'raw_sha256\t%s\n' "$(sha256sum "$raw" | awk '{print $1}')"
  printf 'summary_sha256\t%s\n' "$(sha256sum "$summary" | awk '{print $1}')"
  printf 'assessment_sha256\t%s\n' "$(sha256sum "$assessment" | awk '{print $1}')"
  printf 'candidate_header_absent\tyes\n'
  for artifact in $provenance_files; do
    printf 'source:%s\t%s\n' "$artifact" \
      "$(sha256sum "$repo_root/$artifact" | awk '{print $1}')"
  done
} > "$manifest"

if [ "$analysis_status" -ne 0 ]; then
  echo "compiled-motif host screen stopped; artifacts retained" >&2
  exit "$analysis_status"
fi
echo "compiled-motif host screen selected CPU $(awk -F '\t' '$1 == "selected_cpu" {print $2}' "$assessment")"
