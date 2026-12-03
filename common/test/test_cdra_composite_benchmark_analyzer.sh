#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
analyzer=$script_dir/../bench/analyze_cdra_composite.sh
temporary_dir=$(mktemp -d "${TMPDIR:-/tmp}/ogi-cdra-composite-analyzer.XXXXXX")
trap 'rm -r -- "$temporary_dir"' EXIT HUP INT TERM

raw=$temporary_dir/raw.tsv
summary=$temporary_dir/summary.tsv
comparisons=$temporary_dir/comparisons.tsv
assessment=$temporary_dir/assessment.tsv

printf '%b\n' \
  'pair\tposition\tsample\tschema\tworkload\tvariant\toperations\telapsed_ns\trequested_bytes\tallocator_requested_bytes\treturned_bytes\tcommitted_bytes\tlive_bytes\tpeak_owned_bytes\tpeak_committed_bytes\tcopied_bytes\tcopy_move_constructors\tsaved_pointer_failures\tmetadata_bytes\tbookkeeping_bytes\tdirectory_used_entries\tdirectory_capacity\tdirectory_entry_bytes\tdirectory_used_bytes\tdirectory_provisioned_bytes\tsegments_returned\tsegment_visits\tlargest_free_bytes\tlate_large_success\tvisited_units\tsplits\tcoalesces\texpansion_attempts\texpansion_successes\tallocation_calls\tfull_recovery\tchecksum' \
  > "$raw"

emit_row() {
  sample=$1
  workload=$2
  variant=$3
  elapsed=1000
  requested=100
  allocator_requested=100
  returned=100
  committed=100
  metadata=100
  bookkeeping=250
  directory_used=0
  directory_capacity=0
  directory_entry=0
  directory_used_bytes=0
  directory_provisioned=0
  segments=10
  segment_visits=0
  largest=1000
  visited=40

  case "$variant" in
    page_direct) elapsed=1100 ;;
    page_control) elapsed=1050 ;;
    page_scatter)
      elapsed=1000
      bookkeeping=300
      directory_used=2
      directory_capacity=32
      directory_entry=8
      directory_used_bytes=16
      directory_provisioned=256
      visited=10
      ;;
    chain_allocator) elapsed=1200 ;;
    chain_int) elapsed=1500 ;;
    cdra_pack) elapsed=950 ;;
    cdra_declared) elapsed=925 ;;
    composite4)
      elapsed=900
      bookkeeping=200
      directory_used=3
      directory_capacity=4
      directory_entry=16
      directory_used_bytes=48
      directory_provisioned=64
      segments=18
      segment_visits=18
      visited=20
      ;;
    composite32)
      elapsed=950
      bookkeeping=650
      directory_used=3
      directory_capacity=32
      directory_entry=16
      directory_used_bytes=48
      directory_provisioned=512
      segments=18
      segment_visits=18
      visited=20
      ;;
  esac
  if [ "$workload" = segmented_append ]; then
    requested=100
    allocator_requested=200
    returned=200
    committed=200
  fi

  printf '%s\tAB\t%s\tcdra-composite-v1\t%s\t%s\t10\t%s\t%s\t%s\t%s\t%s\t0\t100\t100\t0\t0\t0\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t1\t%s\t1\t1\t0\t0\t10\t1\t7\n' \
    "$sample" "$sample" "$workload" "$variant" "$elapsed" \
    "$requested" "$allocator_requested" "$returned" "$committed" \
    "$metadata" "$bookkeeping" "$directory_used" "$directory_capacity" \
    "$directory_entry" "$directory_used_bytes" "$directory_provisioned" \
    "$segments" "$segment_visits" "$largest" "$visited" >> "$raw"
}

standard_variants='page_direct page_control page_scatter chain_allocator cdra_pack cdra_declared composite4 composite32'
append_variants='page_direct page_control page_scatter chain_allocator cdra_pack cdra_declared chain_int composite4 composite32'
for sample in 1 2 3; do
  for workload in raw_order chain_trace awkward_capacity; do
    for variant in $standard_variants; do
      emit_row "$sample" "$workload" "$variant"
    done
  done
  for workload in segmented_append planned_segmented_append; do
    for variant in $append_variants; do
      emit_row "$sample" "$workload" "$variant"
    done
  done
  emit_row "$sample" segment_walk composite4
  emit_row "$sample" segment_walk composite32
done

"$analyzer" "$raw" "$summary" "$comparisons" "$assessment"

awk -F '\t' '
  NR == 1 { next }
  { rows++ }
  $NF != "pass" { bad = 1 }
  END { exit !(rows == 44 && !bad) }
' "$summary"

awk -F '\t' '
  $1 == "exact_allocator_capacity" && $4 == "pass" { exact = 1 }
  $1 == "tight_directory_bound" && $2 == 3 && $4 == "pass" { tight = 1 }
  $1 == "tight_directory_storage" && $4 == "pass" { storage = 1 }
  $1 == "workload_bookkeeping_ratio" && $4 == "pass" { bookkeeping = 1 }
  $1 == "largest_free_locality" && $4 == "pass" { locality = 1 }
  $1 == "stable_timing_regressions" && $4 == "pass" { timing = 1 }
  $1 == "preliminary_decision" && $2 == "continue" { decision = 1 }
  END { exit !(exact && tight && storage && bookkeeping && locality && timing && decision) }
' "$assessment"

awk -F '\t' '
  NR > 1 { rows++ }
  END { exit !(rows == 65) }
' "$comparisons"

regressed=$temporary_dir/regressed.tsv
awk -F '\t' -v OFS='\t' '
  NR == 1 { print; next }
  $6 == "composite4" { $8 = 1300 }
  { print }
' "$raw" > "$regressed"
"$analyzer" "$regressed" "$temporary_dir/regressed-summary" \
  "$temporary_dir/regressed-comparisons" "$temporary_dir/regressed-assessment"
awk -F '\t' '
  $1 == "stable_timing_regressions" && $4 == "fail" { timing = 1 }
  $1 == "preliminary_decision" && $2 == "revise" { decision = 1 }
  END { exit !(timing && decision) }
' "$temporary_dir/regressed-assessment"

malformed=$temporary_dir/malformed.tsv
printf 'wrong\theader\n' > "$malformed"
if "$analyzer" "$malformed" "$temporary_dir/a" "$temporary_dir/b" \
    "$temporary_dir/c" >/dev/null 2>&1; then
  echo "malformed analyzer input unexpectedly succeeded" >&2
  exit 1
fi

echo "PASS: CDRA composite analyzer schema, gates, decisions, and rejection"
