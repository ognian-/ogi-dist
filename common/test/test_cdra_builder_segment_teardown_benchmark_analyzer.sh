#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
analyzer=$script_dir/../bench/analyze_cdra_builder_segment_teardown.sh
temporary_dir=$(mktemp -d "${TMPDIR:-/tmp}/ogi-cdra-segment-analyzer.XXXXXX")
trap 'rm -r -- "$temporary_dir"' EXIT HUP INT TERM

raw=$temporary_dir/raw.tsv
summary=$temporary_dir/summary.tsv
comparisons=$temporary_dir/comparisons.tsv
assessment=$temporary_dir/assessment.tsv
header='pair\tposition\tsample\tschema\tworkload\tscale\tvariant\tvalue_kind\toperations\telapsed_ns\trequested_bytes\tallocator_requested_bytes\treturned_bytes\tcommitted_bytes\tlive_bytes\tpeak_owned_bytes\tmetadata_bytes\tfrontier_bytes\tbookkeeping_bytes\tdirectory_used_entries\tdirectory_capacity\tdirectory_bytes\tsegments_returned\tplanned_elements\telements_constructed\tlogical_destroyed_elements\taccounted_elements\tbuilder_constructed_elements\tbuilder_destroyed_elements\tcopy_move_constructors\tdestructor_calls\tsaved_pointer_failures\tallocation_calls\trelease_calls\tallocator_plan_attempts\townership_validation_nodes\trelease_parent_nodes\tsplit_operations\tcoalesce_operations\tbuilder_full_token_validations\tdestruction_segment_visits\tdestruction_element_visits\taccounting_publications\tstate_resets\tcorrupt_rejections\tlargest_free_bytes\tlate_large_success\tfull_recovery\tchecksum\ttimer_boundaries\tglobal_remaining_decrements\tglobal_remaining_tests\treverse_order_failures\tpublication_sequence_failures\topaque_checksum'
printf '%b\n' "$header" > "$raw"

emit_row() {
  workload=$1
  scale=$2
  variant=$3
  sample=$4
  if [ $((sample % 2)) -eq 1 ]; then position=AB; else position=BA; fi
  value_kind=collapsible
  elapsed=$((100000 + sample * 100))
  requested=400
  allocator_requested=512
  returned=512
  committed=512
  peak=512
  metadata=64
  bookkeeping=128
  directory_used=2
  directory_capacity=8
  directory_bytes=128
  segments=2
  builder_constructed=0
  builder_destroyed=0
  allocations=1
  releases=1
  plans=1
  ownership=4
  release_parents=2
  splits=2
  coalesces=2
  validations=0
  segment_visits=2
  resets=0
  checksum=0
  global_decrements=0
  global_tests=0
  opaque_checksum=0

  if [ "$workload" = destroy ]; then
    allocations=0
    releases=0
    plans=0
    ownership=0
    release_parents=0
    splits=0
    coalesces=0
    case "$variant" in
      dual_collapsible)
        elapsed=$((100000 + sample * 100))
        global_decrements=100
        global_tests=104
        ;;
      local_collapsible)
        elapsed=$((80000 + sample * 80))
        ;;
      dual_opaque)
        value_kind=opaque
        elapsed=$((100000 + sample * 100))
        checksum=42
        opaque_checksum=42
        global_decrements=100
        global_tests=104
        ;;
      local_opaque)
        value_kind=opaque
        elapsed=$((90000 + sample * 90))
        checksum=42
        opaque_checksum=42
        ;;
    esac
  elif [ "$variant" = builder ]; then
    builder_constructed=100
    builder_destroyed=100
    validations=1
    resets=1
  fi

  printf '%s\t%s\t%s\tcdra-builder-segment-teardown-v1\t%s\t%s\t%s\t%s' \
    "$sample" "$position" "$sample" "$workload" "$scale" "$variant" \
    "$value_kind" >> "$raw"
  printf '\t100\t%s\t%s\t%s\t%s\t%s\t0\t%s\t%s\t0\t%s\t%s\t%s\t%s\t%s' \
    "$elapsed" "$requested" "$allocator_requested" "$returned" \
    "$committed" "$peak" "$metadata" "$bookkeeping" "$directory_used" \
    "$directory_capacity" "$directory_bytes" "$segments" >> "$raw"
  printf '\t100\t100\t100\t100\t%s\t%s\t0\t100\t0\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s' \
    "$builder_constructed" "$builder_destroyed" "$allocations" "$releases" \
    "$plans" "$ownership" "$release_parents" "$splits" "$coalesces" \
    "$validations" >> "$raw"
  printf '\t%s\t100\t100\t%s\t0\t4294967296\t1\t1\t%s\t2\t%s\t%s\t0\t0\t%s\n' \
    "$segment_visits" "$resets" "$checksum" "$global_decrements" \
    "$global_tests" "$opaque_checksum" >> "$raw"
}

for sample in 1 2 3; do
  for scale in small cache standard; do
    for variant in dual_collapsible local_collapsible dual_opaque local_opaque; do
      emit_row destroy "$scale" "$variant" "$sample"
    done
    for workload in release_partial release_full lifecycle; do
      for variant in builder raw page; do
        emit_row "$workload" "$scale" "$variant" "$sample"
      done
    done
  done
done

CDRA_SEGMENT_TEST_SAMPLES=3 CDRA_SEGMENT_OPAQUE_GATE=0.95 \
  "$analyzer" "$raw" "$summary" "$comparisons" "$assessment"
awk -F '\t' '
  $1 == "matrix" && $2 == "pass" { matrix = 1 }
  $1 == "correctness" && $2 == "pass" { correctness = 1 }
  $1 == "segment_local_work" && $2 == "pass" { work = 1 }
  $1 == "segment_local_candidate" && $2 == "eligible" { eligible = 1 }
  END { exit !(matrix && correctness && work && eligible) }
' "$assessment"

reject() {
  input=$1
  name=$2
  if CDRA_SEGMENT_TEST_SAMPLES=3 CDRA_SEGMENT_OPAQUE_GATE=0.95 \
      "$analyzer" "$input" "$temporary_dir/$name-summary.tsv" \
      "$temporary_dir/$name-comparisons.tsv" \
      "$temporary_dir/$name-assessment.tsv" >/dev/null 2>&1; then
    echo "$name was accepted" >&2
    exit 1
  fi
}

duplicate=$temporary_dir/duplicate.tsv
cp "$raw" "$duplicate"
sed -n '2p' "$raw" >> "$duplicate"
reject "$duplicate" duplicate

missing=$temporary_dir/missing.tsv
sed '$d' "$raw" > "$missing"
reject "$missing" missing

bad_reverse=$temporary_dir/bad-reverse.tsv
awk -F '\t' -v OFS='\t' '
  $5 == "destroy" && $7 == "local_opaque" && !changed {
    $53 = 1
    changed = 1
  }
  { print }
' "$raw" > "$bad_reverse"
reject "$bad_reverse" bad-reverse

bad_publication=$temporary_dir/bad-publication.tsv
awk -F '\t' -v OFS='\t' '
  $5 == "destroy" && $7 == "local_collapsible" && !changed {
    $54 = 1
    changed = 1
  }
  { print }
' "$raw" > "$bad_publication"
reject "$bad_publication" bad-publication

bad_work=$temporary_dir/bad-work.tsv
awk -F '\t' -v OFS='\t' '
  $5 == "destroy" && $7 == "local_opaque" && !changed {
    $51 = 100
    changed = 1
  }
  { print }
' "$raw" > "$bad_work"
reject "$bad_work" bad-work

bad_header=$temporary_dir/bad-header.tsv
sed '1s/opaque_checksum/opaque_digest/' "$raw" > "$bad_header"
reject "$bad_header" bad-header

echo "PASS: CDRA segment teardown analyzer fail-closed matrix"
