#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
analyzer=$script_dir/../bench/analyze_cdra_planned_builder.sh
temporary_dir=$(mktemp -d "${TMPDIR:-/tmp}/ogi-cdra-builder-analyzer.XXXXXX")
trap 'rm -r -- "$temporary_dir"' EXIT HUP INT TERM

raw=$temporary_dir/raw.tsv
summary=$temporary_dir/summary.tsv
comparisons=$temporary_dir/comparisons.tsv
assessment=$temporary_dir/assessment.tsv

printf '%b\n' \
  'pair\tposition\tsample\tschema\tworkload\tvariant\toperations\telapsed_ns\telements_constructed\trequested_bytes\tallocator_requested_bytes\treturned_bytes\tcommitted_bytes\tlive_bytes\tpeak_owned_bytes\tcopied_bytes\tcopy_move_constructors\tdestructor_calls\tsaved_pointer_failures\tmetadata_bytes\tbookkeeping_bytes\tdirectory_used_entries\tdirectory_required_entries\tdirectory_capacity\tdirectory_entry_bytes\tdirectory_used_bytes\tdirectory_provisioned_bytes\tsegments_returned\tsegment_visits\tfull_token_validations\tcursor_creations\tcursor_segment_transitions\tindexed_lookups\tindexed_segment_scans\tlargest_free_bytes\tlate_large_success\tvisited_units\tsplits\tcoalesces\tallocation_calls\trelease_calls\tfragmentation_claims\trejection_observed\tfull_recovery\tchecksum' \
  > "$raw"

emit_row() {
  sample=$1
  workload=$2
  variant=$3
  operations=100
  elapsed=1000
  elements=100
  requested=400
  allocator_requested=512
  returned=512
  committed=512
  peak=512
  destructors=100
  metadata=100
  bookkeeping=300
  directory_used=0
  directory_required=0
  directory_capacity=0
  directory_entry=0
  directory_used_bytes=0
  directory_provisioned=0
  segments=2
  segment_visits=2
  full_validations=0
  cursor_creations=0
  transitions=0
  indexed_lookups=0
  indexed_scans=0
  largest=1024
  visited=10
  allocations=2
  releases=2
  fragmentation=0
  rejection=0

  case "$variant" in
    builder4)
      elapsed=900
      bookkeeping=216
      directory_used=3
      directory_required=3
      directory_capacity=4
      directory_entry=16
      directory_used_bytes=48
      directory_provisioned=64
      segments=6
      ;;
    builder32)
      elapsed=925
      bookkeeping=216
      directory_used=3
      directory_required=3
      directory_capacity=32
      directory_entry=16
      directory_used_bytes=48
      directory_provisioned=512
      segments=6
      ;;
    raw_composite4)
      elapsed=950
      bookkeeping=160
      directory_used=3
      directory_required=3
      directory_capacity=4
      directory_entry=16
      directory_used_bytes=48
      directory_provisioned=64
      segments=6
      ;;
    raw_composite32)
      elapsed=975
      bookkeeping=400
      directory_capacity=32
      directory_entry=16
      directory_provisioned=512
      ;;
    page_scatter)
      elapsed=1000
      bookkeeping=400
      directory_used=1
      directory_required=1
      directory_capacity=32
      directory_entry=8
      directory_used_bytes=8
      directory_provisioned=256
      ;;
    chain_allocator) elapsed=1100 ;;
    chain_int)
      elapsed=1200
      bookkeeping=1000
      ;;
    cdra_single)
      elapsed=850
      returned=1024
      committed=1024
      peak=1024
      ;;
    builder4_reject)
      elapsed=500
      operations=2
      elements=0
      returned=0
      committed=0
      peak=0
      destructors=0
      bookkeeping=216
      directory_required=5
      directory_capacity=4
      directory_entry=16
      directory_provisioned=64
      segments=0
      segment_visits=0
      allocations=2
      releases=0
      fragmentation=44
      rejection=2
      ;;
  esac

  case "$workload" in
    lifecycle)
      case "$variant" in
        builder4|builder32) full_validations=4 ;;
      esac
      ;;
    cursor_walk)
      cursor_creations=2
      case "$variant" in
        builder4|builder32)
          full_validations=6
          transitions=4
          ;;
      esac
      ;;
    indexed_lookup)
      indexed_lookups=20
      indexed_scans=40
      case "$variant" in
        builder4|builder32) full_validations=24 ;;
      esac
      ;;
    fragmented_fallback)
      fragmentation=44
      largest=128
      case "$variant" in
        builder32)
          directory_used=5
          directory_required=5
          segments=10
          full_validations=6
          cursor_creations=2
          transitions=8
          ;;
        raw_composite32)
          directory_used=5
          directory_required=5
          directory_used_bytes=80
          segments=10
          ;;
        page_scatter)
          directory_used=5
          directory_required=5
          directory_used_bytes=40
          segments=10
          ;;
      esac
      ;;
  esac

  printf '%b\n' \
    "$sample\tAB\t$sample\tcdra-builder-v1\t$workload\t$variant\t$operations\t$elapsed\t$elements\t$requested\t$allocator_requested\t$returned\t$committed\t0\t$peak\t0\t0\t$destructors\t0\t$metadata\t$bookkeeping\t$directory_used\t$directory_required\t$directory_capacity\t$directory_entry\t$directory_used_bytes\t$directory_provisioned\t$segments\t$segment_visits\t$full_validations\t$cursor_creations\t$transitions\t$indexed_lookups\t$indexed_scans\t$largest\t1\t$visited\t1\t1\t$allocations\t$releases\t$fragmentation\t$rejection\t1\t7" \
    >> "$raw"
}

all_variants='builder4 builder32 raw_composite4 raw_composite32 page_scatter chain_allocator chain_int cdra_single builder4_reject'
applicable() {
  case "$1:$2" in
    lifecycle:builder4|lifecycle:builder32|lifecycle:raw_composite4|lifecycle:page_scatter|lifecycle:chain_allocator|lifecycle:chain_int|lifecycle:cdra_single) return 0 ;;
    cursor_walk:builder4|cursor_walk:builder32|cursor_walk:raw_composite4|cursor_walk:page_scatter|cursor_walk:chain_allocator|cursor_walk:chain_int|cursor_walk:cdra_single) return 0 ;;
    indexed_lookup:builder4|indexed_lookup:builder32|indexed_lookup:raw_composite4|indexed_lookup:page_scatter|indexed_lookup:chain_allocator|indexed_lookup:cdra_single) return 0 ;;
    fragmented_fallback:builder32|fragmented_fallback:raw_composite32|fragmented_fallback:page_scatter|fragmented_fallback:builder4_reject) return 0 ;;
    *) return 1 ;;
  esac
}

for sample in 1 2 3; do
  for workload in lifecycle cursor_walk indexed_lookup fragmented_fallback; do
    for variant in $all_variants; do
      if applicable "$workload" "$variant"; then
        emit_row "$sample" "$workload" "$variant"
      fi
    done
  done
done

"$analyzer" "$raw" "$summary" "$comparisons" "$assessment"

awk -F '\t' '
  NR == 1 { next }
  { rows++ }
  $NF != "pass" { bad = 1 }
  END { exit !(rows == 24 && !bad) }
' "$summary"

awk -F '\t' '
  $1 == "exact_allocator_capacity" && $4 == "pass" { exact = 1 }
  $1 == "tight_directory_bound" && $2 == "3/3" && $4 == "pass" { tight = 1 }
  $1 == "adversarial_fallback" && $2 == "5/5" && $4 == "pass" { fallback = 1 }
  $1 == "cursor_validation_model" && $4 == "pass" { cursor = 1 }
  $1 == "indexed_validation_model" && $4 == "pass" { indexed = 1 }
  $1 == "additional_batch_surface" && $2 == "defer" { batch = 1 }
  $1 == "preliminary_decision" && $2 == "continue" { decision = 1 }
  END { exit !(exact && tight && fallback && cursor && indexed && batch && decision) }
' "$assessment"

awk -F '\t' '
  NR > 1 { rows++ }
  END { exit !(rows == 19) }
' "$comparisons"

regressed=$temporary_dir/regressed.tsv
awk -F '\t' -v OFS='\t' '
  NR == 1 { print; next }
  $6 == "builder4" { $8 = 1300 }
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
  echo "malformed planned-builder analyzer input unexpectedly succeeded" >&2
  exit 1
fi

echo "PASS: CDRA planned-builder analyzer schema, gates, decisions, and rejection"
